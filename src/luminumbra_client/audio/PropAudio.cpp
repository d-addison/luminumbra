#include "audio/PropAudio.h"
#include "audio/IAudioManager.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <set>
#include <stdexcept>
#include <tuple>

namespace Luminumbra::Client::PropAudio {
namespace {

bool Valid(const Recipe& r) {
    return r.samples >= 16 && r.samples <= kRate && r.decay >= 1 && r.decay <= r.samples &&
           r.gain >= 0.001f && r.gain <= 1 && r.transient >= 0.01f && r.transient <= 1 &&
           r.noise >= 0 && r.noise <= 1 && r.resonance_hz >= 20 && r.resonance_hz <= 20000;
}

bool Valid(const Cue& cue) {
    return Valid(cue.recipe) && cue.phase >= 0 && cue.phase < cue.recipe.samples &&
           std::isfinite(cue.phase_step) && std::isfinite(cue.gain) && cue.gain > 0 &&
           std::isfinite(cue.pitch) && cue.pitch > 0 && std::isfinite(cue.damping) &&
           cue.damping > 0;
}

std::uint64_t RoundEven(std::uint64_t n, std::uint64_t d) {
    const auto q = n / d;
    const auto r = n % d;
    return q + (r > d - r || (r == d - r && q % 2 != 0) ? 1u : 0u);
}

float Signal(const Cue& cue, unsigned frame) {
    const Recipe& r = cue.recipe;
    // Shaft travel modulates the bed. The carrier still runs at audio rate
    // when the shaft moves by less than one source sample per tick.
    const bool shaft = cue.layer == Layer::Loaded || cue.layer == Layer::Coast;
    unsigned phase = frame;
    float pulse = 1;
    if (cue.continuous) {
        if (shaft) {
            const double turn = (cue.phase + frame * cue.phase_step) / r.samples;
            pulse = 0.7f + 0.3f * static_cast<float>(std::cos(2 * std::numbers::pi * turn));
            phase = (static_cast<unsigned>(cue.sample % r.samples) + frame) % r.samples;
        } else {
            phase = (static_cast<unsigned>(cue.phase) + frame) % r.samples;
        }
    }
    const auto t = static_cast<float>(phase);
    const float frequency = std::min(22000.0f, r.resonance_hz * cue.pitch);
    const float mode = std::cos(2.0f * std::numbers::pi_v<float> * frequency * t / kRate);
    // Stateless noise makes isolated stems, block splits and seeks agree.
    unsigned bits = phase * 747796405u + 2891336453u;
    bits = ((bits >> ((bits >> 28u) + 4u)) ^ bits) * 277803737u;
    const float noise = static_cast<float>(bits >> 16u) / 32768.0f - 1.0f;
    float signal = mode * 0.6f + r.noise * noise * 0.4f;
    float envelope = 1;
    if (cue.continuous) {
        // A short flat join has identical value and first difference on wrap.
        const float edge = static_cast<float>(std::min(phase, r.samples - 1 - phase));
        envelope = std::clamp((edge - 1) / 8, 0.0f, 1.0f);
    } else {
        if (phase == 0)
            signal = r.transient;
        envelope = std::exp(-cue.damping * t / static_cast<float>(r.decay)) *
                   (1 - t / static_cast<float>(r.samples - 1));
    }
    return signal * envelope * pulse * r.gain * cue.gain;
}
} // namespace

bool PartSound::Covers(std::span<const Layer> required, std::uint64_t expected_revision) const {
    if (!Props::ValidId(kit_id) || !Props::ValidId(part_id) || !Props::ValidId(surface_id) ||
        !Props::ValidId(material_id) || !Props::ValidId(sound_id) || !revision ||
        revision != expected_revision || required.empty())
        return false;
    for (const auto& [id, layer] : events)
        if (!Props::ValidId(id) || !layers.contains(layer))
            return false;
    for (const auto& [other, recipe] : impact_overrides)
        if (!Props::ValidId(other) || other <= material_id || !Valid(recipe))
            return false;
    for (const auto& [layer, recipe] : layers)
        if (!Valid(recipe))
            return false;
    return std::ranges::all_of(required, [&](Layer layer) { return layers.contains(layer); });
}

const Recipe& PartSound::Require(Layer layer) const {
    const auto found = layers.find(layer);
    if (found == layers.end() || !Valid(found->second))
        throw std::invalid_argument("Missing or silent prop fallback");
    return found->second;
}

std::uint64_t FrameSample(unsigned frame, unsigned rate_p, unsigned rate_q) {
    if (!rate_p || !rate_q || frame > std::numeric_limits<std::uint64_t>::max() / kRate / rate_q)
        throw std::invalid_argument("Invalid clip sample rate or range");
    return RoundEven(std::uint64_t{frame} * kRate * rate_q, rate_p);
}

bool ValidMarkers(std::span<const Marker> markers, std::uint64_t duration, bool loop) {
    std::set<std::string> ids;
    const Marker* previous = nullptr;
    for (const Marker& m : markers) {
        if (!Props::ValidId(m.clip_id) || !Props::ValidId(m.marker_id) || !Props::ValidId(m.role) ||
            !Props::ValidId(m.event_id) || !Props::ValidId(m.contact_id) || m.direction < -1 ||
            m.direction > 1 || m.sample > duration || (loop && m.sample == duration) ||
            !ids.insert(m.marker_id).second ||
            (previous &&
             (m.clip_id != previous->clip_id ||
              std::tie(m.sample, m.marker_id) < std::tie(previous->sample, previous->marker_id))))
            return false;
        previous = &m;
    }
    return previous != nullptr && duration != 0;
}

std::vector<Cue> ResolveMarkers(const PartSound& sound,
                                std::span<const Marker> markers,
                                const Site& site,
                                std::uint64_t ordinal,
                                std::uint64_t tick_start,
                                std::span<const Crossing> crossings) {
    if (tick_start > std::numeric_limits<std::uint64_t>::max() - kTick)
        throw std::overflow_error("Prop sample overflow");
    std::vector<Cue> result;
    std::set<Event> emitted;
    for (const auto& crossing : crossings) {
        const std::int64_t a = crossing.before;
        const std::int64_t b = crossing.after;
        if (!((a < 0 && b >= 0) || (a > 0 && b <= 0)))
            continue;
        const auto offset = RoundEven(static_cast<std::uint64_t>(std::abs(a)) * kTick,
                                      static_cast<std::uint64_t>(std::abs(b - a)));
        for (const auto& m : markers) {
            if (m.role != site.role || m.contact_id != crossing.contact_id ||
                (m.direction && m.direction != (a < b ? 1 : -1)))
                continue;
            if (!sound.events.contains(m.event_id) || sound.events.at(m.event_id) != m.layer)
                throw std::invalid_argument("Unbound prop marker");
            Event event{site, ordinal, m.marker_id, crossing.loop};
            if (emitted.insert(event).second)
                result.push_back(
                    {event, m.layer, tick_start + offset, crossing.point, sound.Require(m.layer)});
        }
    }
    std::ranges::sort(result, [](const Cue& a, const Cue& b) {
        return std::tie(a.sample, a.event) < std::tie(b.sample, b.event);
    });
    return result;
}

void MixDry(std::span<const Cue> cues, std::uint64_t start, std::span<float> output) {
    std::ranges::fill(output, 0.0f);
    for (const Cue& cue : cues) {
        if (!Valid(cue))
            throw std::invalid_argument("Invalid prop voice");
        const auto length = cue.continuous ? kTick : cue.recipe.samples;
        const auto skip = start > cue.sample ? start - cue.sample : 0;
        const auto delay = cue.sample > start ? cue.sample - start : 0;
        if (skip >= length || delay >= output.size())
            continue;
        auto i = static_cast<std::size_t>(delay);
        for (auto j = static_cast<unsigned>(skip); i < output.size() && j < length; ++i, ++j)
            output[i] += Signal(cue, j);
    }
    for (float& sample : output)
        sample = std::clamp(sample, -1.0f, 1.0f);
}

bool Queue::Submit(const Cue& cue) {
    // Fail before recording a receipt so a corrected cue still plays.
    if (!Valid(cue))
        throw std::invalid_argument("Invalid prop voice");
    auto& receipt = receipts[cue.event.site][cue.event.marker];
    if (cue.event.ordinal < receipt.ordinal)
        return false;
    if (cue.event.ordinal > receipt.ordinal) {
        receipt.ordinal = cue.event.ordinal;
        receipt.loops.clear();
    }
    if (!receipt.loops.insert(cue.event.loop).second)
        return false;
    pending.push_back(cue);
    return true;
}

void Queue::Flush(IAudioManager* manager) {
    if (manager && manager->IsPlaybackEnabled() && !pending.empty()) {
        std::vector<PropVoice> voices;
        voices.reserve(pending.size());
        for (const auto& cue : pending) {
            const auto& r = cue.recipe;
            const auto size = cue.continuous ? kTick : r.samples;
            auto& voice = voices.emplace_back(
                PropVoice{cue.sample,
                          cue.point,
                          r.suppress_recording || cue.continuous ? std::string{} : r.bank_event,
                          cue.gain,
                          cue.pitch,
                          std::vector<float>(size)});
            MixDry({&cue, 1}, cue.sample, voice.fallback);
        }
        manager->PlayPropVoices(voices);
    }
    pending.clear();
}

} // namespace Luminumbra::Client::PropAudio
