#pragma once

#include "body/BipedMotion.h"
#include "body/ProfileEpoch.h"
#include "net/BodyPrediction.h"
#include "world/AuthorityBootDescriptor.h"

namespace Luminumbra::Replay {

// A development companion, independent of LREC1. One set of consumed ticks
// drives all three presets. A pin covers the three compiled profiles in
// BipedPreset order, their rig, restrictions and trusted module revision.
inline constexpr std::uint16_t kBodyTraceVersion = 1;
inline constexpr std::size_t kMaxTraceTicks = 4096;
inline constexpr std::size_t kMaxTraceBytes = 64 * 1024 * 1024;

struct BodyTraceEdit {
    std::uint16_t use_ticks = 6;
    std::uint16_t turn_mdeg = 30000;
    friend bool operator==(const BodyTraceEdit&, const BodyTraceEdit&) = default;
};

struct BodyTraceFrame {
    BodyTickRecord input;
    Net::BodyProxyRevision view;
    std::uint64_t geometry = 0;
    std::optional<BodyTraceEdit> edit; // applies before Read at input.tick
    std::string profiles;              // only on an edit
    // In typed body-key order. A committed action can outlive several edits.
    std::vector<std::uint32_t> action_revisions;
};

struct BodyTrace {
    world::AuthorityBootDescriptor boot;
    std::string build;
    std::string profiles;
    std::vector<BodyTraceFrame> frames;
};

[[nodiscard]] std::string EncodeBodyTrace(const BodyTrace& trace);
bool DecodeBodyTrace(std::string_view bytes, BodyTrace& out, std::string& error);

// Observations in the same typed key order as BodyStepResult::published.
struct TraceOwner {
    body::BodyKey key;
    std::uint32_t action_revision = 0;
    std::uint16_t duration = 0;
    std::array<std::int64_t, 3> from_mm{};
    std::array<std::int64_t, 3> proposed_mm{};
    body::WorkBudget work;
    std::vector<body::EdgeReceipt> receipts;
    friend bool operator==(const TraceOwner&, const TraceOwner&) = default;
};

// Isolated fixed-step host. Advance takes a whole merged source set at the
// consumption barrier, never a packet arrival or a predicted tick. Recording
// is a passive copy after publication. No world, renderer or live input owner.
class BodyTracePlayer {
public:
    BodyTracePlayer(const world::AuthorityBootDescriptor& boot,
                    body::BipedPreset preset,
                    bool record,
                    bool reverse_storage = false,
                    std::span<const body::ProfilePeer> peers = {});

    [[nodiscard]] body::ProfileError Stage(std::uint64_t tick, BodyTraceEdit edit);
    [[nodiscard]] body::ProfileError
    Admit(std::uint32_t peer, const body::ProfileOffer& offer, std::string_view refusal = {});
    bool Advance(BodyTickRecord input, const Net::BodyPredictionProxy& proxy, std::string& error);
    // A fresh player validates the entire companion before stepping. Re-fetch
    // frozen inputs by tick, including for the first tick after each edit.
    using Observer = std::function<void(const BodyTracePlayer&)>;
    bool Play(const BodyTrace& trace,
              const Net::BodyProxySource& source,
              std::string& error,
              const Observer& published = {});

    [[nodiscard]] const body::ProfileEpoch& epochs() const {
        return epochs_;
    }
    [[nodiscard]] const BodyTrace& trace() const {
        return trace_;
    }
    [[nodiscard]] bool recording() const {
        return record_;
    }
    [[nodiscard]] const body::EpochResult& last() const {
        return last_;
    }
    [[nodiscard]] const std::vector<TraceOwner>& owners() const {
        return owners_;
    }
    [[nodiscard]] const BodyReplayWork& work() const {
        return work_;
    }
    [[nodiscard]] const body::BodyRegistry& registry() const {
        return registry_;
    }
    [[nodiscard]] std::uint64_t digest() const {
        return digest_;
    }
    [[nodiscard]] std::uint64_t inputs() const {
        return inputs_;
    }

private:
    bool Run(BodyTickRecord input,
             const Net::BodyPredictionProxy& proxy,
             const BodyTraceFrame* expected,
             std::string& error);

    body::BipedPreset preset_;
    body::BipedStances stances_;
    body::ProfileEpoch epochs_;
    body::BodyRegistry registry_;
    BodyReplayWork work_;
    body::EpochResult last_;
    std::vector<TraceOwner> owners_;
    BodyTrace trace_;
    bool record_;
    std::size_t bytes_ = 0;
    std::optional<BodyTraceEdit> pending_;
    std::uint64_t digest_ = 0;
    std::uint64_t inputs_ = 0;
};
} // namespace Luminumbra::Replay
