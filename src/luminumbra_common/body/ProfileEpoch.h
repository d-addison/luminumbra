#pragma once

#include "body/BodyProfile.h"
#include "body/BodyStep.h"

#include <optional>

namespace Luminumbra::Net {
class BodyPrediction;
}

namespace luminumbra::body {

// Reliable admission names one particular transition, including the tick.
// The host freezes membership at boot. An empty roster is local development.
struct ProfilePeer {
    std::uint32_t id = 0;
    std::weak_ptr<Luminumbra::Net::BodyPrediction> prediction;
};

struct ProfileOffer {
    std::uint64_t tick = 0;
    std::uint32_t epoch = 0;
    std::string previous;
    std::string authority;
    std::string modules;
    friend bool operator==(const ProfileOffer&, const ProfileOffer&) = default;
};

struct ProfileGeneration {
    std::uint32_t epoch = 1;
    std::shared_ptr<const BodyProfile> profile;
    std::string modules;
};

struct EpochReceipt {
    BodyKey owner;
    EdgeReceipt receipt;
    friend bool operator==(const EpochReceipt&, const EpochReceipt&) = default;
};

inline constexpr std::uint8_t kProfileChanged = 1;

// Passed to the host only for the duration of one attempt. New actions use
// current. An action continuing from the preceding publication uses Action.
struct EpochBoundary {
    ProfileGeneration current;
    struct Commitment {
        BodyKey owner;
        ProfileGeneration generation;
    };
    std::vector<Commitment> committed;
    [[nodiscard]] const ProfileGeneration& Action(BodyKey owner) const;
};

struct EpochResult {
    BodyStepResult step;
    ProfileError refusal; // an edit may be refused while the old generation steps
    std::vector<EpochReceipt> disposed;
    bool activated = false;
};

// Single simulation owner. Submit votes at the host barrier, never from a
// worker callback. The adapter stages input on the supplied scratch registry
// before Read. Only a complete Publish can replace the registry and generation.
class ProfileEpoch {
public:
    using Prepare = std::function<bool(BodyRegistry&, const EpochBoundary&, StepHooks&)>;

    ProfileEpoch(const ProfileInputs& initial,
                 std::string modules,
                 std::span<const ProfilePeer> peers = {});
    [[nodiscard]] const ProfileGeneration& current() const {
        return boundary_.current;
    }
    [[nodiscard]] const std::optional<ProfileOffer>& offer() const {
        return offer_;
    }
    [[nodiscard]] std::uint64_t tick() const {
        return tick_;
    }

    // Empty rule on success. A failed compile never replaces an earlier edit.
    [[nodiscard]] ProfileError
    Stage(std::uint64_t tick, const ProfileInputs& edit, std::string_view modules);
    [[nodiscard]] ProfileError
    Admit(std::uint32_t peer, const ProfileOffer& offer, std::string_view refusal = {});
    [[nodiscard]] EpochResult
    Step(BodyRegistry& registry, std::uint64_t tick, const Prepare& prepare);

private:
    struct Vote {
        ProfilePeer peer;
        bool admitted = false;
        ProfileError refusal;
    };
    [[nodiscard]] ProfileError Admission() const;

    RigGeometry rig_;
    std::string mode_;
    std::string server_;
    std::vector<Vote> votes_;
    std::uint64_t tick_ = 0;
    bool stepping_ = false;
    EpochBoundary boundary_;
    std::optional<ProfileOffer> offer_;
    std::shared_ptr<const BodyProfile> pending_;
};

} // namespace luminumbra::body
