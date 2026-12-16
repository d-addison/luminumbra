#pragma once

#include "luminumbra_common/props/MaterialResolver.h"

#include <glm/vec3.hpp>

#include <compare>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Client {
class IAudioManager;
}

namespace Luminumbra::Client::PropAudio {

inline constexpr unsigned kRate = 48000;
inline constexpr unsigned kTick = 1600;

enum class Layer {
    Contact,
    Refusal,
    Footstep,
    Impact,
    Scrape,
    Roll,
    Start,
    Loaded,
    Coast,
    Jam,
    Stop,
    Wind,
    Drip,
    Fire,
    Field,
    Ignite,
    Extinguish,
    BurnOut,
    Crack,
    Release,
    FragmentImpact,
    Settle,
    Collapse
};

// Mandatory authored approximation, in linear amplitude and 48 kHz samples.
// The optional recording may independently be unavailable or suppressed.
struct Recipe {
    unsigned samples = 0;
    unsigned decay = 0;
    float gain = 0;
    float transient = 0;
    float noise = 0;
    float resonance_hz = 0;
    std::string bank_event;
    bool suppress_recording = false;
};

struct PartSound {
    std::string kit_id, part_id, surface_id, material_id, sound_id;
    std::uint64_t revision = 0;
    std::map<Layer, Recipe> layers;
    std::map<std::string, Layer> events;
    std::map<std::string, Recipe> impact_overrides; // only on the lower material ID

    [[nodiscard]] bool Covers(std::span<const Layer> required,
                              std::uint64_t expected_revision) const;
    [[nodiscard]] const Recipe& Require(Layer layer) const;
};
using SoundMaterials = Props::MaterialResolver<PartSound>;

struct Site {
    std::uint64_t instance, generation;
    std::string role;
    auto operator<=>(const Site&) const = default;
};

struct Event {
    Site site;
    std::uint64_t ordinal;
    std::string marker;
    std::int64_t loop = 0;
    auto operator<=>(const Event&) const = default;
};

struct Cue {
    Event event;
    Layer layer;
    std::uint64_t sample;
    glm::vec3 point;
    Recipe recipe;
    float gain = 1;
    float pitch = 1;
    float damping = 1;
    double phase = 0;
    // A loop observation owns exactly one simulation interval. Resume from
    // measured travel, even after a cold baseline or a virtualized interval.
    bool continuous = false;
    double phase_step = 1; // signed source samples per output sample
};

struct Marker {
    std::string clip_id, marker_id, role, event_id;
    std::uint64_t sample;
    std::string contact_id;
    int direction; // -1 reverse, 0 either, +1 forward
    Layer layer;
};

struct Crossing {
    std::string contact_id;
    std::int32_t before, after; // signed distances from the actual contact plane
    std::int64_t loop;
    glm::vec3 point;
};

[[nodiscard]] std::uint64_t FrameSample(unsigned frame, unsigned rate_p, unsigned rate_q);
[[nodiscard]] bool ValidMarkers(std::span<const Marker> markers, std::uint64_t duration, bool loop);
[[nodiscard]] std::vector<Cue> ResolveMarkers(const PartSound& sound,
                                              std::span<const Marker> markers,
                                              const Site& site,
                                              std::uint64_t ordinal,
                                              std::uint64_t tick_start,
                                              std::span<const Crossing> crossings);

// Render a dry, pre-propagation mono stem. The output span may cover any
// portion of the timeline, including a subrange crossing a loop boundary.
void MixDry(std::span<const Cue> cues, std::uint64_t start, std::span<float> output);

// One per world presentation. Input is in committed event order per marker.
// A correction reusing an ordinal cannot play its contact a second time.
class Queue {
public:
    bool Submit(const Cue& cue);
    void Flush(IAudioManager* manager);
    [[nodiscard]] std::span<const Cue> Pending() const {
        return pending;
    }
    void Forget(const Site& site) {
        receipts.erase(site);
    }

private:
    struct Receipt {
        std::uint64_t ordinal = 0;
        std::set<std::int64_t> loops;
    };
    // Beds advance by tick, contact and fire transitions by their own ordinals.
    std::map<Site, std::map<std::string, Receipt>> receipts;
    std::vector<Cue> pending;
};

} // namespace Luminumbra::Client::PropAudio
