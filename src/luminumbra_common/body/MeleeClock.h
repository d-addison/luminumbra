#pragma once

#include "body/BipedMotion.h"

namespace luminumbra::body {

enum class MeleeScheme : std::uint8_t {
    Directional,
    FiveWay,
    Simple
};
enum class MeleePhase : std::uint8_t {
    Ready,
    Windup,
    Release,
    Recovery,
    Reset
};
enum class Strike : std::uint8_t {
    Light,
    Heavy,
    Riposte,
    Master
};
enum class Defense : std::uint8_t {
    Open,
    Parry,
    Perfect,
    Block,
    Broken
};
enum class Reaction : std::uint8_t {
    None,
    Flinch,
    Stagger,
    Knockdown
};

// Handling.melee and handling.guard remain V1 presses. Module verbs address
// started actions, leaving core cancel and the per-channel FIFO to the ledger.
enum class MeleeVerb : std::uint8_t {
    Heavy = 1,
    Feint,
    Morph,
    Select,
    Correct,
    Cancel,
    Chain,
    Counter
};
enum class MeleeRefusal : std::uint8_t {
    Payload = 64,
    Window,
    Committed,
    Stamina,
    Chain,
    Equipment
};

struct MeleeRules {
    std::uint16_t light_cost = 0;
    std::uint16_t heavy_cost = 0;
    std::array<std::uint8_t, 3> combo{};
    std::array<std::uint8_t, 5> opposing{};
};

inline constexpr std::uint16_t kMeleeSchema = 1;
inline constexpr std::size_t kMeleeHitLimit = 16;
inline constexpr std::int32_t kReleaseTurn = 5 * 256;

struct MeleeHit {
    BodyKey target;
    std::uint8_t ordinal = 0;
    friend bool operator==(const MeleeHit&, const MeleeHit&) = default;
};

// This slice coexists with the traversal/ground action slot. Action identity
// is the initiating edge in the body's session and control epoch.
struct MeleeState {
    MeleeScheme scheme = MeleeScheme::Directional;
    MeleePhase phase = MeleePhase::Ready;
    Strike variant = Strike::Light;
    std::uint32_t action = 0;
    std::uint64_t start = 0;
    std::uint8_t elapsed = 0;
    std::uint8_t sector = 1;
    std::uint8_t stance = 1;
    std::uint8_t windup = 0, release = 0, recovery = 0;
    std::uint8_t progress = 0; // completed release ticks, including drag/accel
    std::uint16_t spent = 0;
    std::uint32_t morph = 0, cancel = 0;
    std::uint8_t link = 0;
    std::uint32_t follow = 0;
    std::uint8_t next_sector = 0;
    std::uint32_t guard = 0;
    std::uint8_t guard_age = 0;
    std::uint8_t reply = 0, counter = 0;
    Reaction reaction = Reaction::None;
    std::uint8_t remaining = 0;
    std::uint8_t injured = 0;
    std::uint8_t broken = 0;
    std::uint8_t hit_count = 0;
    std::array<MeleeHit, kMeleeHitLimit> hits{};
    friend bool operator==(const MeleeState&, const MeleeState&) = default;

    [[nodiscard]] Defense Defend(std::uint8_t incoming) const;
    [[nodiscard]] bool Contains(MeleeHit hit) const;
    [[nodiscard]] bool Record(MeleeHit hit);
    void Parried(std::uint8_t incoming);
    void Stop();
    // A downed body has no swing to recover from or follow up.
    void GoDown();
    void React(Reaction kind, std::uint8_t duration, bool leg, bool guard_break);
};

inline constexpr std::uint16_t kMeleeBytes = 50 + 14 * kMeleeHitLimit;
[[nodiscard]] bool ReadMelee(const BodyProfile& profile, const BodyState& state, MeleeState& out);
[[nodiscard]] bool
WriteMelee(const BodyProfile& profile, const MeleeState& memory, BodyState& state);

// One attempt, one body. Begin advances the previous boundary before
// legality is tested, so the final legal buffer tick can start immediately.
class MeleeClock {
public:
    [[nodiscard]] bool Begin(const BodyProfile& profile,
                             const BodyState& previous,
                             const MeleeRules& rules,
                             BodyLoad load = {},
                             MeleeState* initial = nullptr);
    [[nodiscard]] bool Owns(const BodyEdge& edge) const;
    [[nodiscard]] LegalityVerdict Legal(const LegalityQuery& query) const;
    [[nodiscard]] bool Decide(const ResolvedTick& input);
    [[nodiscard]] std::uint16_t debit() const {
        return debit_;
    }
    [[nodiscard]] std::uint8_t from() const {
        return from_;
    }
    [[nodiscard]] std::uint8_t buffer() const {
        return buffer_;
    }

    MeleeState state{};

private:
    [[nodiscard]] LegalityVerdict Apply(const QueuedEdge& queued);
    [[nodiscard]] LegalityVerdict
    Start(std::uint32_t sequence, std::uint8_t sector, Strike variant, std::uint8_t link);
    [[nodiscard]] bool Charge(std::uint16_t amount);

    MeleeRules rules_{};
    BipedPreset preset_ = BipedPreset::Balanced;
    std::uint16_t module_ = 0;
    std::uint64_t tick_ = 0;
    std::uint16_t stamina_ = 0, debit_ = 0;
    bool resources_ = false, busy_ = false;
    std::uint8_t extra_ = 0, from_ = 0, buffer_ = 0;
};
} // namespace luminumbra::body
