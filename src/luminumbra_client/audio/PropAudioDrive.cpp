#include "audio/PropAudioDrive.h"
#include "rendering/kit/SurfaceStateModel.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <tuple>

namespace Luminumbra::Client::PropAudio {
namespace {

std::uint64_t Sample(std::uint64_t tick) {
    if (tick >= std::numeric_limits<std::uint64_t>::max() / kTick)
        throw std::overflow_error("Prop tick out of range");
    return tick * kTick;
}

float InverseMass(const Surface& surface, glm::vec3 point, glm::vec3 normal) {
    if (surface.inverse_kg == 0)
        return 0;
    const auto arm = glm::cross(point - surface.center, normal);
    return surface.inverse_kg + glm::dot(arm, surface.inverse_inertia * arm);
}

const PartSound&
Resolve(const SoundMaterials& rows, const Surface& surface, std::uint64_t revision) {
    const auto* row = rows.Resolve(surface.material_id);
    if (!row || row->material_id != surface.material_id || row->revision != revision ||
        !(surface.size > 0 && surface.damping > 0 && surface.wet >= 0 && surface.wet <= 1))
        throw std::invalid_argument("Invalid contact surface");
    return *row;
}

std::string Partner(const Site& other) {
    return std::to_string(other.instance) + "/" + std::to_string(other.generation) + "/" +
           other.role;
}

Cue Hit(const Contact& hit,
        const Surface& side,
        const PartSound& row,
        Layer layer,
        std::uint64_t tick,
        float energy,
        const Event& event) {
    // Keep the linear energy range below the peak limiter. A harder hit
    // excites higher modes, while mounting and moisture shorten the tail.
    const float hardness = std::min(1.0f, energy / 20);
    return {event,
            layer,
            Sample(tick),
            hit.point,
            row.Require(layer),
            std::min(1.0f, energy * 0.05f) * (1 - side.wet * 0.5f),
            (1 + hardness * 0.25f) / side.size,
            side.damping * (1 + side.wet)};
}

} // namespace

float ImpactEnergy(const Contact& hit) {
    const float inverse = InverseMass(hit.striker, hit.point, hit.normal) +
                          InverseMass(hit.receiver, hit.point, hit.normal);
    return hit.closing_mps > 0 && inverse > 0 ? 0.5f * hit.closing_mps * hit.closing_mps / inverse
                                              : 0;
}

std::vector<Cue> ContactMixer::Advance(const SoundMaterials& rows,
                                       std::uint64_t revision,
                                       std::uint64_t tick,
                                       std::span<const Contact> contacts) {
    if (last_tick && tick <= *last_tick)
        return {};
    std::map<Pair, const Contact*> strongest;
    for (const auto& hit : contacts) {
        const auto key = std::minmax(hit.striker.site, hit.receiver.site);
        auto& best = strongest[key];
        const auto rank = [](const Contact& h) {
            return std::tuple{ImpactEnergy(h),
                              std::abs(h.slip_mps),
                              std::abs(h.rim_mps),
                              h.load_n,
                              h.point.x,
                              h.point.y,
                              h.point.z};
        };
        if (!best || rank(hit) > rank(*best))
            best = &hit;
    }

    std::vector<Cue> result;
    std::map<Pair, Motion> next;
    for (const auto& [pair, ptr] : strongest) {
        const auto& hit = *ptr;
        const auto lower = [](const Surface& side) {
            return std::tie(side.material_id, side.site);
        };
        const bool flip = lower(hit.receiver) < lower(hit.striker);
        const auto& a = flip ? hit.receiver : hit.striker;
        const auto& b = flip ? hit.striker : hit.receiver;
        const auto& first = Resolve(rows, a, revision);
        const auto& second = Resolve(rows, b, revision);
        const auto energy = ImpactEnergy(hit);
        Event event{pair.first, tick, Partner(pair.second)};
        if (energy > 0) {
            if (hit.footstep) {
                result.push_back(Hit(hit,
                                     hit.receiver,
                                     flip ? first : second,
                                     Layer::Footstep,
                                     tick,
                                     energy,
                                     event));
            } else {
                auto attack = Hit(hit, a, first, Layer::Impact, tick, energy, event);
                const auto special = first.impact_overrides.find(b.material_id);
                if (special != first.impact_overrides.end()) {
                    attack.recipe = special->second;
                } else {
                    event.marker += "/support";
                    result.push_back(Hit(hit, b, second, Layer::Impact, tick, energy, event));
                }
                result.push_back(attack);
            }
        }

        auto& motion = next[pair];
        if (const auto old = touching.find(pair); old != touching.end())
            motion = old->second;
        const auto previous = motion.layer;
        const float slip = std::abs(hit.slip_mps);
        const float rim = std::abs(hit.rim_mps);
        if (slip > 0.05f)
            motion.layer = Layer::Scrape;
        else if (rim > 0.05f)
            motion.layer = Layer::Roll;
        if (!motion.layer)
            continue;
        const bool scraping = *motion.layer == Layer::Scrape;
        const float speed = scraping ? slip : rim;
        if (motion.layer != previous)
            motion = Motion{motion.layer};
        motion.quiet = speed < 0.03f ? motion.quiet + 1 : 0;
        if (motion.quiet >= 2) {
            motion = {};
            continue;
        }
        const float wet = (a.wet + b.wet) * 0.5f;
        const float loud = std::clamp(hit.load_n * std::max(speed, 0.01f) * 0.01f, 0.001f, 1.0f);
        const float seam = hit.seam_pitch_m > 0 ? speed / hit.seam_pitch_m : 0;
        event.marker = Partner(pair.second) + (scraping ? "/scrape" : "/roll");
        const auto& recipe = first.Require(*motion.layer);
        result.push_back({event,
                          *motion.layer,
                          Sample(tick),
                          hit.point,
                          recipe,
                          loud * (1 - 0.5f * wet),
                          std::clamp(0.5f + speed + seam * 0.01f, 0.25f, 4.0f),
                          1 + wet,
                          static_cast<double>(motion.phase),
                          true});
        motion.phase = (motion.phase + kTick) % recipe.samples;
    }
    touching.swap(next);
    last_tick = tick;
    return result;
}

std::vector<Cue> Drive(const PartSound& sound,
                       const Site& site,
                       glm::vec3 point,
                       std::uint64_t tick,
                       std::optional<Mode> previous,
                       Machine shaft) {
    std::vector<Cue> cues;
    if (!std::isfinite(shaft.turns) || !std::isfinite(shaft.turns_per_second) ||
        !std::isfinite(shaft.effort))
        throw std::invalid_argument("Invalid shaft observation");
    if (previous && *previous == Mode::Stopped && shaft.mode != Mode::Stopped &&
        shaft.mode != Mode::Jammed)
        cues.push_back({{site, tick, "start"},
                        Layer::Start,
                        Sample(tick),
                        point,
                        sound.Require(Layer::Start)});
    if (shaft.mode == Mode::Stopped) {
        if (previous && *previous != Mode::Stopped)
            cues.push_back({{site, tick, "stop"},
                            Layer::Stop,
                            Sample(tick),
                            point,
                            sound.Require(Layer::Stop)});
        return cues;
    }
    const bool jam = shaft.mode == Mode::Jammed;
    const bool coast = shaft.mode == Mode::Coasting;
    const auto layer = jam ? Layer::Jam : coast ? Layer::Coast : Layer::Loaded;
    const auto& r = sound.Require(layer);
    const float speed = std::abs(shaft.turns_per_second);
    const float strength = std::clamp(coast ? speed : shaft.effort, 0.05f, 1.0f);
    const float phase = shaft.turns - std::floor(shaft.turns);
    const double cursor = jam ? static_cast<double>(Sample(tick) % r.samples)
                              : static_cast<double>(phase) * r.samples;
    const double step = jam ? 1.0 : static_cast<double>(shaft.turns_per_second) * r.samples / kRate;
    cues.push_back({{site, tick, "drive"},
                    layer,
                    Sample(tick),
                    point,
                    r,
                    strength,
                    jam ? 1.0f : std::clamp(speed, 0.1f, 4.0f),
                    1,
                    cursor,
                    true,
                    step});
    return cues;
}

std::optional<Cue> Bed(const PartSound& sound,
                       const Site& site,
                       glm::vec3 point,
                       std::uint64_t tick,
                       Layer layer,
                       float strength) {
    if (strength <= 0)
        return std::nullopt;
    const auto& r = sound.Require(layer);
    return Cue{{site, tick, "bed_" + std::to_string(static_cast<int>(layer))},
               layer,
               Sample(tick),
               point,
               r,
               std::min(1.0f, strength),
               1,
               1,
               static_cast<double>(Sample(tick) % r.samples),
               true};
}

std::vector<Cue> Destruction(const PartSound& sound, std::span<const DestructionEvent> events) {
    std::vector<Cue> cues;
    std::set<Event> emitted;
    for (const auto& e : events) {
        if (e.layer < Layer::Crack || e.layer > Layer::Collapse)
            throw std::invalid_argument("Unknown destruction layer");
        if ((e.layer == Layer::Collapse && !e.support_lost) || !emitted.insert(e.event).second)
            continue;
        cues.push_back({e.event, e.layer, e.sample, e.point, sound.Require(e.layer)});
    }
    std::ranges::sort(cues, [](const Cue& a, const Cue& b) {
        return std::tie(a.sample, a.event.ordinal, a.layer, a.event) <
               std::tie(b.sample, b.event.ordinal, b.layer, b.event);
    });
    // Simultaneous warning and release retain their causal onset order.
    std::map<Site, std::uint64_t> warnings;
    for (auto& cue : cues) {
        if (cue.layer == Layer::Crack)
            warnings[cue.event.site] = cue.sample;
        if (cue.layer == Layer::Release && warnings.contains(cue.event.site) &&
            warnings.at(cue.event.site) == cue.sample)
            ++cue.sample;
    }
    return cues;
}

FirePresentation PresentFire(const PartSound& sound,
                             const Site& site,
                             glm::vec3 point,
                             std::uint64_t tick,
                             const Components::CombustibleComponent& fuel,
                             const Components::PropCombustionComponent& prop,
                             bool draw,
                             bool light_available) {
    if (sound.material_id != prop.material_id)
        throw std::invalid_argument("Fire sound material mismatch");
    FirePresentation output;
    const bool burning = fuel.state() == Components::BurnState::Burning;
    const float heat = static_cast<float>(prop.heat_milli) * 0.001f;
    if (draw) {
        const auto surface = Rendering::SurfaceStateModel::Combustion(
            heat,
            static_cast<float>(prop.char_milli) * 0.001f,
            burning,
            fuel.state() == Components::BurnState::Burnt && prop.ember_ticks_remaining != 0);
        output.char_fraction = surface.char_fraction;
        output.ember_glow = surface.ember_glow;
        output.flame = burning ? heat : 0;
        output.smoke = burning || prop.ember_ticks_remaining ? heat * 0.5f : 0;
        if (burning && light_available)
            output.light = Components::PointLightComponent{{1, 0.45f, 0.1f}, 3 * heat, 4 * heat};
    }
    if (burning)
        output.crackle = Bed(sound, site, point, tick, Layer::Fire, std::max(0.1f, heat));
    return output;
}

Cue FireChange(const PartSound& sound,
               const Site& site,
               glm::vec3 point,
               const Components::FireTransition& change) {
    using State = Components::BurnState;
    if (site.instance != change.id || change.before == change.after)
        throw std::invalid_argument("Invalid fire transition");
    const auto layer = change.after == State::Burnt     ? Layer::BurnOut
                       : change.after == State::Burning ? Layer::Ignite
                                                        : Layer::Extinguish;
    return {
        {site, change.ordinal, "burn"}, layer, Sample(change.tick), point, sound.Require(layer)};
}

} // namespace Luminumbra::Client::PropAudio
