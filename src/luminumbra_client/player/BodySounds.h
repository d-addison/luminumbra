#pragma once

#include "luminumbra_common/body/BodySoundEvents.h"

#include <span>
#include <vector>

namespace Luminumbra::Client {

struct BodySoundUpdate {
    std::vector<luminumbra::body::BodySoundEvent> play;
    std::vector<luminumbra::body::BodySoundId> fade; // started, then rejected by a correction
};

// One body's presentation timeline. It copies committed or predicted states and
// never writes to them, so it needs no audio device and cannot move a body.
class BodySoundTimeline {
public:
    // Contiguous states in tick order. States already seen are ignored. When a
    // correction rewrote some of them, only sounds that were never heard play.
    [[nodiscard]] BodySoundUpdate Observe(std::span<const luminumbra::body::BodyState> states);
    void Clear();

private:
    struct Heard {
        luminumbra::body::BodySoundId id;     // the contact in the current states
        luminumbra::body::BodySoundId played; // the id its sound started with
        bool absent = false;                  // heard once, but no longer in the current states
        bool faded = false;
    };
    [[nodiscard]] BodySoundUpdate Reconcile(std::uint64_t first);

    std::vector<luminumbra::body::BodyState> states_;
    std::vector<Heard> heard_;
};

// Whether a foot or the whole body struck a surface, so the surface material names the sound.
[[nodiscard]] bool StrikesSurface(const luminumbra::body::BodySoundEvent& event);

} // namespace Luminumbra::Client
