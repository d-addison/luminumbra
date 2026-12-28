#include "audio/WorldSounds.h"

#include "audio/BodyActionSounds.h"
#include "audio/WorldSoundDetail.h"
#include "luminumbra_common/body/BodySoundEvents.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace Luminumbra::Client::Audio {
namespace {
namespace body = luminumbra::body;
using namespace Detail;

// Sustained sounds of the listener's surroundings. One source per key, one key per place.
constexpr std::size_t kRoundPlaces = 5;
constexpr std::size_t kAirPlaces = 3;
enum Bed : std::uint64_t {
    kWindRound = 1,
    kRainRound = kWindRound + kRoundPlaces,
    kAir = kRainRound + kRoundPlaces,
    kLeaves = kAir + kAirPlaces,
    kShore = kLeaves + 2,
};

constexpr std::uint64_t kWindStrainSalt = 0x77;
constexpr std::uint64_t kLoadStrainSalt = 0x6a;
constexpr std::uint64_t kStrikeSalt = 0x53;
constexpr std::uint64_t kCueSalt = 0x43;
constexpr std::uint64_t kThunderSalt = 0x54;
constexpr std::uint64_t kFireSalt = 0x46;
constexpr std::uint64_t kSnapSalt = 0x73;
constexpr std::uint64_t kSlideSalt = 0x4c;
constexpr std::uint64_t kClimbSalt = 0x4d;
constexpr std::uint64_t kBreathSalt = 0x42;
constexpr std::uint64_t kAirSalt = 0x41;

// A sprint; faster contacts are full strength.
constexpr float kFullStepMmS = 6'000.0f;
// The controller counts a landing from 500 mm/s and calls 8 m/s hard.
constexpr float kSoftLandMmS = 500.0f;
constexpr float kHardLandMmS = 8'000.0f;
constexpr float kFullStamina = 10'000.0f;
constexpr float kTiredBelow = 0.5f;
constexpr float kClimbStillMmS = 100.0f;
constexpr float kFullClimbMmS = 2'000.0f;
// Air roars past the ears above a sprinting jump, and at full strength near terminal speed.
constexpr float kAirFromMmS = 8'000.0f;
constexpr float kAirFullMmS = 45'000.0f;
// The wind at which outdoor wind is at full strength.
constexpr float kFullWindMps = 20.0f;
constexpr float kFarThunderM = 1'500.0f;
// Wind and rain are heard from this many places around the listener, rain from a little
// above the ear. Wind is mostly heard from where it blows.
constexpr float kWindM = 10.0f;
constexpr float kUpwindPart = 0.4f;
constexpr float kRainM = 8.0f;
constexpr float kRainAboveM = 3.0f;
constexpr float kRainTurn = 0.45f;
// Under cover they draw together towards the opening, which becomes their source.
constexpr float kOpeningM = 6.0f;
constexpr float kDrawTogether = 0.65f;
// The air of a cave is close and on every side.
constexpr float kAirM = 3.0f;
constexpr float kAirTurn = 0.4f;
// A tree and a stretch of shore are wide: two halves, this far from the middle.
constexpr float kTreeHalfM = 3.0f;
constexpr float kShoreHalfM = 5.0f;
constexpr float kHalfDb = -3.0f;
// The low air of a cave belongs to closed spaces, not to the foot of a cliff.
constexpr float kEnclosedBelow = 0.4f;
constexpr float kSmoulderHeat = 0.05f;
constexpr float kCrackleRangeM = 25.0f;
constexpr float kCracklePauseS = 0.9f; // Mean, at half heat.
constexpr float kLongestPauseS = 6.0f;
constexpr float kTogetherOdds = 0.35f; // That the next snap follows at once.
constexpr float kPopOdds = 0.12f;
constexpr float kFireWideM = 0.8f;
constexpr float kFireHalfM = 0.9f;

std::uint64_t BodyId(std::uint64_t salt, const body::BodySoundId& id) {
    return Id(salt, BodyKeyId(salt, id.key), id.session_epoch, id.tick, id.kind, id.detail);
}

float Speed(const body::BodyState& state) {
    const glm::vec3 v(static_cast<float>(state.velocity_mm_s[0]),
                      static_cast<float>(state.velocity_mm_s[1]),
                      static_cast<float>(state.velocity_mm_s[2]));
    return glm::length(v);
}

float StrikeIntensity(const body::BodySoundEvent& event) {
    const auto speed = static_cast<float>(event.speed_mm_s);
    if (event.id.kind == body::BodySoundKind::Land)
        return 0.3f + 0.7f * Unit((speed - kSoftLandMmS) / (kHardLandMmS - kSoftLandMmS));
    return std::max(0.1f, Unit(speed / kFullStepMmS));
}

std::string_view ContactName(SurfaceContact contact) {
    switch (contact) {
        case SurfaceContact::Footstep:
            return "footstep";
        case SurfaceContact::Impact:
            return "impact";
        case SurfaceContact::Scrape:
            return "scrape";
        case SurfaceContact::None:
            break;
    }
    return "";
}

} // namespace

std::string_view GroundMaterialId(MaterialType support) noexcept {
    switch (support) {
        case MaterialType::Stone:
            return "stone";
        case MaterialType::Soil:
            return "soil";
        case MaterialType::Grass:
            return "grass";
        case MaterialType::Sand:
            return "sand";
        case MaterialType::Deepslate:
            return "deepslate";
        case MaterialType::LuminCrystal:
            return "lumin_crystal";
        case MaterialType::Air:
        case MaterialType::Water:
            break;
    }
    return {};
}

void SoundGaps::UnknownMaterial(const std::string& id) {
    if (m_materials.insert(id).second)
        m_new.push_back(id.empty() ? "a contact without a surface material"
                                   : "no physical material \"" + id + "\"");
}

void SoundGaps::MissingEvent(const std::string& name, bool log) {
    if (m_events.insert(name).second && log)
        m_new.push_back("no sound event for \"" + name + "\"");
}

void SoundGaps::AwaitingRecording(const std::string& event) {
    if (m_awaited.insert(event).second)
        m_new.push_back("no recording yet for \"" + event + "\"");
}

std::vector<std::string> SoundGaps::TakeNew() {
    return std::exchange(m_new, {});
}

bool SendWorldSound(SoundMixer* sounds,
                    const Materials::PhysicalMaterialRegistry* materials,
                    const WorldSound& sound,
                    SoundGaps& gaps,
                    SoundHandle* started) {
    if (started)
        *started = {};
    SoundRequest request{.state = sound.state,
                         .event_id = sound.event_id,
                         .delay_s = sound.delay_s,
                         .echo = sound.echo};
    const bool log = sounds && !sounds->Library().Events().empty();
    if (sound.contact == SurfaceContact::None) {
        const auto event = sounds ? sounds->Library().Find(sound.event) : std::nullopt;
        if (!event) {
            gaps.MissingEvent(sound.event, log);
            return false;
        }
        request.event = *event;
    } else {
        const auto* material = materials ? materials->Find(sound.material) : nullptr;
        if (!material) {
            gaps.UnknownMaterial(sound.material);
            return false;
        }
        const auto& binding = sound.contact == SurfaceContact::Footstep ? material->footstep
                              : sound.contact == SurfaceContact::Impact ? material->impact
                                                                        : material->scrape;
        const auto resolved = sounds ? sounds->Library().Resolve(binding) : std::nullopt;
        if (!resolved) {
            gaps.MissingEvent(sound.material + "." + std::string(ContactName(sound.contact)), log);
            return false;
        }
        request.event = resolved->event;
        request.state.gain_db += resolved->gain_db;
        request.state.pitch *= resolved->pitch;
    }
    if (const auto& event = sounds->Library().Events()[request.event]; event.awaits_recording) {
        gaps.AwaitingRecording(event.name);
        return true;
    }
    const SoundHandle handle =
        sound.sustain != 0 ? sounds->Sustain(sound.sustain, request) : sounds->Play(request);
    if (started)
        *started = handle;
    return true;
}

bool HasEvents(const SoundMixer* sounds, std::initializer_list<std::string_view> names) {
    return sounds && std::all_of(names.begin(), names.end(), [&](std::string_view name) {
               return sounds->Library().Find(name).has_value();
           });
}

std::vector<WorldSound> BodyEventSounds(const body::BodySoundEvent& event,
                                        const GroundSurface& ground,
                                        const glm::vec3& at,
                                        float load_kg) {
    std::vector<WorldSound> out;
    const bool strikes = event.id.kind == body::BodySoundKind::Footstep ||
                         event.id.kind == body::BodySoundKind::Land;
    const bool wade = event.medium == static_cast<std::uint8_t>(body::SurfaceMode::Wade);
    const float weight = strikes ? Unit(load_kg / 30.0f) : 0.0f;
    const float intensity = Unit(StrikeIntensity(event) * (1.0f + 0.5f * weight));
    if (strikes && !wade) {
        out.push_back(Surface(ground, SurfaceContact::Footstep, at, intensity));
        out.back().event_id = BodyId(kStrikeSalt, event.id);
        out.back().state.pitch *= 1.0f - weight * 0.12f;
        if (event.id.kind == body::BodySoundKind::Footstep)
            out.back().state.gain_db -= 3.0f * std::min<unsigned>(event.posture, 2);
    }
    if (std::string cue(body::BodySoundCue(event)); !cue.empty()) {
        std::replace(cue.begin(), cue.end(), '.', '_'); // Event names have no dots.
        out.push_back(Named(cue, at, intensity, wade ? 1.0f : ground.wetness));
        out.back().event_id = BodyId(kCueSalt, event.id);
        out.back().state.gain_db += weight * 4.0f;
    }
    return out;
}

void RejectBodyEvent(SoundMixer& sounds, const body::BodySoundId& id) {
    sounds.Reject(Id(kLoadStrainSalt, BodyId(kStrikeSalt, id)));
    sounds.Reject(BodyId(kStrikeSalt, id));
    sounds.Reject(BodyId(kCueSalt, id));
}

std::vector<WorldSound> BodyMotionSounds::Frame(const body::BodyState& state,
                                                const GroundSurface& ground,
                                                const glm::vec3& at) {
    std::vector<WorldSound> out;
    const float speed = Speed(state);
    const auto action = body::SoundAction(state);
    if (action == body::BodySoundAction::Slide && state.support.kind != body::SupportKind::None) {
        out.push_back(Lasting(Surface(ground, SurfaceContact::Scrape, at, speed / kFullStepMmS),
                              BodyKeyId(kSlideSalt, state.key)));
    }
    const bool ladder = action == body::BodySoundAction::Ladder;
    if ((ladder || action == body::BodySoundAction::Climb) && speed >= kClimbStillMmS) {
        out.push_back(Lasting(
            Named(ladder ? "ladder_move" : "climb_move", at, speed / kFullClimbMmS, ground.wetness),
            BodyKeyId(kClimbSalt, state.key)));
    }
    if (state.support.kind == body::SupportKind::None && speed > kAirFromMmS &&
        state.medium != static_cast<std::uint8_t>(body::SurfaceMode::Swim)) {
        out.push_back(
            Lasting(Named("body_air_rush", at, (speed - kAirFromMmS) / (kAirFullMmS - kAirFromMmS)),
                    BodyKeyId(kAirSalt, state.key)));
    }
    const auto who = BodyKeyId(kBreathSalt, state.key);
    if (state.stamina > 0 || state.fatigue > 0)
        m_uses_stamina.insert(who);
    const float left = static_cast<float>(state.stamina) / kFullStamina;
    const float effort = Unit(1.0f - left / kTiredBelow + state.fatigue / kFullStamina);
    if (m_uses_stamina.contains(who) && effort > 0.0f &&
        state.medium != static_cast<std::uint8_t>(body::SurfaceMode::Swim)) {
        auto breath = Named("body_breath", at, effort);
        breath.state.pitch = 0.85f + 0.25f * effort;
        breath.state.gain_db = -12.0f * (1.0f - effort);
        out.push_back(Lasting(std::move(breath), who));
    }
    return out;
}

const StructureSurface*
StructureAt(std::span<const StructureSurface> surfaces, const glm::vec3& at, bool floor) {
    const StructureSurface* best = nullptr;
    float distance = 0.3f; // Allow for the rounded edge of a stamped voxel.
    for (const auto& surface : surfaces) {
        if (surface.material.empty() || !glm::all(glm::greaterThan(surface.high, surface.low)))
            continue;
        auto nearest = glm::clamp(at, surface.low, surface.high);
        if (floor) {
            if (at.x != nearest.x || at.z != nearest.z)
                continue;
            nearest.y = surface.high.y;
        }
        const auto gap = glm::distance(at, nearest);
        if (gap < distance || (gap == distance && best && surface.key < best->key)) {
            best = &surface;
            distance = gap;
        }
    }
    return best;
}

WorldSound StructureSounds::Load(const WorldSound& contact) {
    auto sound = Named("structure_strain", contact.state.position, 0.0f);
    sound.state.parameters = contact.state.parameters;
    sound.state.pitch = contact.state.pitch;
    sound.state.gain_db = contact.state.gain_db - 3.0f;
    sound.event_id = Id(kLoadStrainSalt, contact.event_id);
    return sound;
}

std::vector<WorldSound> StructureSounds::Wind(std::span<const StructureSurface> surfaces,
                                              const glm::vec3& listener,
                                              const WeatherHeard& weather,
                                              std::uint64_t tick) {
    // A gust strains the face across the wind. Group adjoining boxes of a piece
    // and sound only the nearest three pieces. A piece that has sounded keeps its pause while it
    // stays in earshot, even when others come nearer; no history survives leaving earshot.
    constexpr float range = 35.0f;
    constexpr float breeze = 5.0f;
    const float wind = glm::length(weather.wind_mps);
    const float force = Unit((wind - breeze) / (kFullWindMps - breeze));
    std::vector<std::pair<float, const StructureSurface*>> nearby;
    if (force > 0.0f) {
        for (const auto& surface : surfaces) {
            if (surface.material.empty() || !glm::all(glm::greaterThan(surface.high, surface.low)))
                continue;
            const auto at = glm::clamp(listener, surface.low, surface.high);
            if (const float distance = glm::distance(listener, at); distance <= range)
                nearby.emplace_back(distance, &surface);
        }
    }
    std::stable_sort(nearby.begin(), nearby.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first < b.first : a.second->key < b.second->key;
    });
    std::map<std::uint64_t, std::uint64_t> next;
    for (const auto& [distance, face] : nearby)
        if (const auto old = m_next.find(face->key); old != m_next.end())
            next.emplace(face->key, old->second);
    std::set<std::uint64_t> counted;
    std::vector<WorldSound> out;
    for (const auto& [distance, face] : nearby) {
        const auto key = face->key;
        if (!counted.insert(key).second)
            continue;
        if (counted.size() > 3)
            break;
        const auto old = m_next.find(key);
        auto due = old == m_next.end() ? tick : old->second;
        if (tick >= due) {
            const auto size = face->high - face->low;
            const float across =
                (size.x * std::abs(weather.wind_mps.y) + size.z * std::abs(weather.wind_mps.x)) /
                wind;
            const float strength = force * Unit(size.y * across / 4.0f);
            const auto id = Id(kWindStrainSalt, key, tick);
            const auto centre = (face->low + face->high) * 0.5f;
            auto sound = Named("structure_strain", centre, strength, weather.precipitation);
            sound.event_id = id;
            sound.state.pitch = 0.8f + 0.4f * Fraction(Id(id, 1));
            out.push_back(std::move(sound));
            // At 30 ticks per second, less often in a light wind.
            due = tick + static_cast<std::uint64_t>((60 + 120 * Fraction(id)) / (0.5f + force));
        }
        next[key] = due;
    }
    m_next = std::move(next);
    return out;
}

WorldSound AnimalStep(const GroundSurface& ground, bool wading, const glm::vec3& at) {
    constexpr float kIntensity = 0.5f;
    return wading ? Named("step_wade", at, kIntensity, 1.0f)
                  : Surface(ground, SurfaceContact::Footstep, at, kIntensity);
}

float AnimalStepLength(float hip_height_m, float speed_mps) noexcept {
    constexpr float kGravity = 9.81f;
    const float hip = std::max(hip_height_m, 0.05f);
    const float froude = speed_mps * speed_mps / (kGravity * hip);
    return std::max(0.02f, 0.5f * 2.3f * hip * std::pow(froude, 0.3f));
}

AnimalFrame
AnimalSounds::Frame(std::span<const AnimalHeard> animals, const glm::vec3& listener, float dt) {
    // The simulation moves an animal at 30 Hz, between frames of any length.
    constexpr float kSpeedSmoothingS = 0.2f;
    constexpr float kTeleportM = 5.0f;
    constexpr float kWalkFromMps = 0.35f; // As the drawn walk starts and stops.
    constexpr float kWalkUntilMps = 0.15f;
    constexpr float kWingbeatM = 3.0f;
    constexpr float kVoiceIntensity = 0.7f;
    AnimalFrame frame;
    std::map<std::uint64_t, Seen> seen;
    struct Voice {
        bool threatens;
        float distance;
        std::uint64_t key;
        WorldSound sound;
    };
    std::vector<Voice> voices;
    for (const auto& animal : animals) {
        const float distance = glm::distance(animal.position, listener);
        if (distance > kCallRangeM)
            continue;
        const auto call = [&] {
            return "creature_" + std::string(animal.species.empty() ? "unknown" : animal.species) +
                   "_call";
        };
        if (animal.doing == AnimalDoing::Threatening)
            frame.silenced.push_back(call());
        const auto old = m_seen.find(animal.key);
        if (old == m_seen.end() && animal.doing != AnimalDoing::Threatening) {
            seen.emplace(animal.key, Seen{.position = animal.position, .doing = animal.doing});
            continue;
        }
        Seen now = old == m_seen.end() ? Seen{.position = animal.position} : old->second;
        if (dt > 0.0f) {
            now.rest_s = std::max(0.0f, now.rest_s - dt);
            const bool wings = animal.movement == AnimalMovement::Wings;
            const auto delta = animal.position - now.position;
            const float moved = wings ? glm::length(delta) : std::hypot(delta.x, delta.z);
            if (wings != now.flying || moved > kTeleportM) {
                now.phase = 0.0f;
                now.speed_mps = 0.0f;
                now.walking = false;
            }
            now.flying = wings;
            now.position = animal.position;
            if (moved <= kTeleportM) {
                now.speed_mps +=
                    (moved / dt - now.speed_mps) * (1.0f - std::exp(-dt / kSpeedSmoothingS));
                now.walking = now.speed_mps > (now.walking ? kWalkUntilMps : kWalkFromMps);
                if (now.walking && animal.movement != AnimalMovement::DrawnFeet) {
                    now.phase +=
                        moved /
                        (wings ? kWingbeatM : AnimalStepLength(animal.hip_height_m, now.speed_mps));
                    if (now.phase >= 1.0f) {
                        now.phase -= std::floor(now.phase);
                        if (distance <= kStepRangeM) {
                            if (wings)
                                frame.sounds.push_back(
                                    Named(ActionCue(animal.movement), animal.position, 0.5f));
                            else
                                frame.steps.push_back(animal.position);
                        }
                    }
                }
            }
        }
        const bool new_warning = animal.doing == AnimalDoing::Threatening &&
                                 animal.warning_tick.has_value() &&
                                 animal.warning_tick != now.warning_tick;
        if (animal.doing != now.doing || new_warning) {
            std::string event;
            float range = kCallRangeM;
            switch (animal.doing) {
                case AnimalDoing::Fleeing:
                case AnimalDoing::Hunting:
                case AnimalDoing::Threatening: // its call, until there are growls
                    event = call();
                    break;
                case AnimalDoing::Eating:
                    event = ActionCue(animal.doing);
                    range = kEatRangeM;
                    break;
                case AnimalDoing::Drinking:
                    event = ActionCue(animal.doing);
                    range = kEatRangeM;
                    break;
                case AnimalDoing::Sleeping:
                    event = ActionCue(animal.doing);
                    range = kSleepRangeM;
                    break;
                case AnimalDoing::Quiet:
                    break;
            }
            now.doing = animal.doing;
            if (animal.doing != AnimalDoing::Threatening)
                now.warning_tick.reset();
            else if (animal.warning_tick)
                now.warning_tick = animal.warning_tick;
            const bool threatens = animal.doing == AnimalDoing::Threatening;
            if (!event.empty() && distance <= range && (threatens || now.rest_s <= 0.0f)) {
                now.rest_s = kVoiceRestS;
                const float intensity = kVoiceIntensity * animal.voice;
                voices.push_back({threatens,
                                  distance,
                                  animal.key,
                                  Named(event, animal.position, threatens ? 1.0f : intensity)});
            }
        }
        seen.emplace(animal.key, now);
    }
    m_seen = std::move(seen);
    std::sort(voices.begin(), voices.end(), [](const Voice& a, const Voice& b) {
        if (a.threatens != b.threatens)
            return a.threatens;
        return a.distance != b.distance ? a.distance < b.distance : a.key < b.key;
    });
    for (std::size_t i = 0; i < std::min(voices.size(), kMaxVoices); ++i)
        frame.sounds.push_back(std::move(voices[i].sound));
    return frame;
}

void UseKnownVoices(const SoundLibrary* library, std::span<AnimalHeard> animals) {
    if (!library || library->Events().empty())
        return;
    for (auto& animal : animals)
        if (!library->Find("creature_" + std::string(animal.species) + "_call"))
            animal.species = {};
}

std::vector<WorldSound> ColonySounds::Frame(std::span<const NestHeard> nests, float dt) {
    std::vector<WorldSound> out;
    std::map<std::uint64_t, Seen> seen;
    for (const auto& nest : nests) {
        Seen now{.deliveries = nest.deliveries, .foragers = nest.foragers};
        if (const auto old = m_seen.find(nest.key); old != m_seen.end()) {
            now.rest_s = std::max(0.0f, old->second.rest_s - dt);
            // A forager that joins or leaves changes the sum without a delivery.
            if (nest.foragers == old->second.foragers && nest.deliveries > old->second.deliveries &&
                now.rest_s <= 0.0f) {
                out.push_back(Named("creature_colony", nest.position, 0.5f));
                now.rest_s = kRestS;
            }
        }
        seen.emplace(nest.key, now);
    }
    m_seen = std::move(seen);
    return out;
}

ListenerPlace ShelterGlide::Follow(ListenerPlace place, float dt) {
    // What shelter does is heard per metre walked. Standing still, a closing door still
    // takes a few seconds.
    constexpr float kPerMetre = 0.05f;
    constexpr float kPerSecond = 0.10f;
    constexpr float kOpeningTauS = 1.0f;
    constexpr float kJumpM = 8.0f; // Farther than anyone moves between two frames.
    const float moved = glm::distance(place.position, m_position);
    const float openness = Detail::Unit(place.openness);
    if (!m_started || !(moved <= kJumpM)) {
        m_started = true;
        m_openness = openness;
        m_opening = place.opening;
    } else {
        const float time = std::isfinite(dt) ? std::max(dt, 0.0f) : 0.0f;
        const float step = kPerMetre * moved + kPerSecond * time;
        m_openness += std::clamp(openness - m_openness, -step, step);
        m_opening += (place.opening - m_opening) * (1.0f - std::exp(-time / kOpeningTauS));
    }
    m_position = place.position;
    place.openness = m_openness;
    place.opening = m_opening;
    return place;
}

std::vector<WorldSound> SurroundingSounds(const ListenerPlace& place,
                                          const WeatherHeard& weather,
                                          const std::optional<TreeHeard>& tree,
                                          const std::optional<glm::vec3>& shore) {
    std::vector<WorldSound> out;
    if (place.underwater) {
        out.push_back(Lasting(Named("air_underwater", place.position, 1.0f, 1.0f), kAir));
        return out;
    }
    const float cover = CoverOf(place.openness);
    const float speed = glm::length(weather.wind_mps);
    const float wind = Unit(speed / kFullWindMps);
    const float rain = weather.snow ? 0.0f : Unit(weather.precipitation);
    // One set of places, indoors and out. Walking into a cave changes how they sound and
    // starts, stops and swaps nothing.
    const auto bed = [&](std::string_view event,
                         std::uint64_t key,
                         float share,
                         const glm::vec3& from,
                         float strength) {
        if (strength <= 0.0f)
            return;
        const glm::vec3 at =
            place.position + glm::mix(from, place.opening * kOpeningM, kDrawTogether * cover);
        out.push_back(Lasting(Covered(Named(event, at, strength, rain), cover), key));
        out.back().state.gain_db = 10.0f * std::log10(share);
    };
    const float upwind = speed > 1e-3f ? std::atan2(-weather.wind_mps.y, -weather.wind_mps.x) : 0;
    const float other_wind = (1.0f - kUpwindPart) / static_cast<float>(kRoundPlaces - 1);
    for (std::size_t i = 0; i < kRoundPlaces; ++i) {
        bed("wind_open",
            kWindRound + i,
            i == 0 ? kUpwindPart : other_wind,
            OnCircle(i, kRoundPlaces, upwind, kWindM),
            wind);
        bed("rain_open",
            kRainRound + i,
            1.0f / static_cast<float>(kRoundPlaces),
            OnCircle(i, kRoundPlaces, kRainTurn, kRainM) + glm::vec3(0.0f, kRainAboveM, 0.0f),
            rain);
    }
    // Two unrelated halves, left and right of the middle as the listener sees it.
    const auto wide = [&](const WorldSound& sound, std::uint64_t key, float half_m) {
        const glm::vec3 to = sound.state.position - place.position;
        const float flat = std::hypot(to.x, to.z);
        const glm::vec3 across =
            flat > 0.1f ? glm::vec3(-to.z, 0.0f, to.x) / flat : glm::vec3(1.0f, 0.0f, 0.0f);
        // Close by they stay close, or a bank at one's feet would grow quieter.
        const float reach = std::min(half_m, 0.8f * flat);
        for (std::uint64_t half = 0; half < 2; ++half) {
            out.push_back(Lasting(sound, key + half));
            out.back().state.position += across * (half == 0 ? reach : -reach);
            out.back().state.gain_db += kHalfDb;
        }
    };
    if (tree && wind > 0.0f)
        wide(Named("leaves_wind", tree->position, wind, tree->precipitation), kLeaves, kTreeHalfM);
    if (shore)
        wide(Named("shore_water", *shore, wind, 1.0f), kShore, kShoreHalfM);
    // The event's start_above and stop_below decide when a place counts as enclosed.
    if (const float enclosed = 1.0f - Unit(place.openness / kEnclosedBelow); enclosed > 0.0f) {
        for (std::size_t i = 0; i < kAirPlaces; ++i) {
            out.push_back(Lasting(Named("air_enclosed",
                                        place.position + OnCircle(i, kAirPlaces, kAirTurn, kAirM),
                                        enclosed),
                                  kAir + i));
            out.back().state.gain_db = -10.0f * std::log10(static_cast<float>(kAirPlaces));
        }
    }
    return out;
}

WorldSound ThunderSound(const StrikeHeard& strike) {
    auto sound = Named(strike.distance_m < kFarThunderM ? "thunder_near" : "thunder_far",
                       strike.position,
                       strike.magnitude);
    sound.event_id = Id(kThunderSalt,
                        strike.tick,
                        std::llround(strike.position.x * 100.0f),
                        std::llround(strike.position.z * 100.0f));
    return sound;
}

std::vector<WorldSound> ThunderSounds(const StrikeHeard& strike, const ThunderArrivals& arrivals) {
    std::vector<WorldSound> out;
    out.reserve(arrivals.count);
    const WorldSound base = ThunderSound(strike);
    for (const auto& arrival : arrivals) {
        WorldSound sound = base;
        sound.delay_s = arrival.delay_seconds;
        sound.echo = arrival.reflection;
        sound.state.gain_db = 20.0f * std::log10(std::min(arrival.level, 1.0f));
        sound.state.lowpass_hz = arrival.low_pass_hz;
        // Each arrival is its own happening, or the second would be dropped as a repeat.
        if (arrival.reflection)
            sound.event_id = Id(sound.event_id, out.size());
        out.push_back(std::move(sound));
    }
    return out;
}

bool FireSounds::Lit(const FireSource& source) {
    return source.phase == FirePhase::Burning || source.embers > 0.0f ||
           source.heat > kSmoulderHeat;
}

std::vector<std::size_t> FireSounds::Nearest(std::span<const FireSource> sources,
                                             const glm::vec3& listener) {
    std::vector<std::pair<float, std::size_t>> lit;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        const float distance = glm::distance(sources[i].position, listener);
        if (distance <= kRangeM && Lit(sources[i]))
            lit.emplace_back(distance, i);
    }
    std::sort(lit.begin(), lit.end(), [&](const auto& a, const auto& b) {
        return std::pair(a.first, sources[a.second].key) <
               std::pair(b.first, sources[b.second].key);
    });
    if (lit.size() > kMaxFires)
        lit.resize(kMaxFires);
    std::vector<std::size_t> chosen;
    chosen.reserve(lit.size());
    for (const auto& entry : lit)
        chosen.push_back(entry.second);
    return chosen;
}

std::vector<std::size_t> FireSounds::Changing(std::span<const FireSource> sources,
                                              const glm::vec3& listener) const {
    std::vector<std::size_t> changed;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (!(glm::distance(sources[i].position, listener) <= kRangeM))
            continue;
        const auto before = m_seen.find(sources[i].key);
        if (before != m_seen.end() && before->second != sources[i].phase)
            changed.push_back(i);
    }
    return changed;
}

void FireShelter::BeginFrame(float dt) {
    m_measured = 0;
    for (auto it = m_fires.begin(); it != m_fires.end();) {
        it->second.age_s += dt;
        it = it->second.age_s > kForgetS ? m_fires.erase(it) : std::next(it);
    }
}

float FireShelter::At(std::uint64_t key, float fallback, const std::function<float()>& measure) {
    const auto found = m_fires.find(key);
    const bool known = found != m_fires.end();
    if ((!known || found->second.age_s >= kRefreshS) && m_measured < kMeasuresPerFrame && measure) {
        ++m_measured;
        m_fires[key] = {std::clamp(measure(), 0.0f, 1.0f), 0.0f};
        return m_fires[key].shelter;
    }
    return known ? found->second.shelter : fallback;
}

std::vector<WorldSound> FireSounds::Frame(std::span<const FireSource> sources,
                                          const glm::vec3& listener,
                                          float precipitation) {
    return Frame(sources, listener, precipitation, 0.0f);
}

std::vector<WorldSound> FireSounds::Frame(std::span<const FireSource> sources,
                                          const glm::vec3& listener,
                                          float precipitation,
                                          float dt) {
    std::vector<WorldSound> out;
    std::map<std::uint64_t, FirePhase> seen;
    std::vector<std::pair<float, const FireSource*>> lit;
    for (const auto& source : sources) {
        const float distance = glm::distance(source.position, listener);
        if (!(distance <= kRangeM))
            continue;
        seen.emplace(source.key, source.phase);
        if (Lit(source))
            lit.emplace_back(distance, &source);
        const auto before = m_seen.find(source.key);
        if (before == m_seen.end() || before->second == source.phase)
            continue;
        if (source.phase == FirePhase::Burning)
            out.push_back(Named("fire_catch", source.position, source.fuel, source.moisture));
        else if (before->second == FirePhase::Burning)
            out.push_back(Named(source.phase == FirePhase::Burnt ? "fire_collapse" : "fire_douse",
                                source.position,
                                1.0f,
                                source.moisture));
    }
    m_seen = std::move(seen);

    std::sort(lit.begin(), lit.end(), [](const auto& a, const auto& b) {
        return std::pair(a.first, a.second->key) < std::pair(b.first, b.second->key);
    });
    if (lit.size() > kMaxFires)
        lit.resize(kMaxFires);
    for (const auto& [distance, source] : lit) {
        std::string_view event = "fire_smoulder"; // Hot, but it has not caught.
        float strength = source->heat;
        if (source->phase == FirePhase::Burning) {
            event = "fire_burn";
            // The heat of the flame where the world knows it, otherwise the fuel left.
            strength = std::max(0.1f, Unit(source->heat > 0.0f ? source->heat : source->fuel));
        } else if (source->embers > 0.0f) {
            event = "fire_embers";
            strength = source->embers;
        }
        // A fire is as wide as it burns: two unrelated halves, left and right as seen.
        const glm::vec3 to = source->position - listener;
        const float flat = std::hypot(to.x, to.z);
        const glm::vec3 across =
            flat > 0.1f ? glm::vec3(-to.z, 0.0f, to.x) / flat : glm::vec3(0.0f);
        const float reach = std::min(kFireHalfM, 0.5f * flat);
        // Damp fuel hisses: the event decides how wetness sounds.
        for (const std::uint64_t half : {0u, 1u}) {
            out.push_back(Lasting(Named(event,
                                        source->position + across * (half == 0 ? reach : -reach),
                                        strength,
                                        std::max(source->moisture, precipitation)),
                                  Id(kFireSalt, source->key, half)));
            const float wind = Unit(source->wind_mps / kFullWindMps);
            out.back().state.gain_db = kHalfDb + 2.0f * wind * strength;
            out.back().state.pitch = 1.0f + 0.12f * wind;
        }
    }
    Crackle(lit, dt, out);
    return out;
}

// Wood bursts at uneven moments: a few snaps close together, then a pause.
void FireSounds::Crackle(std::span<const std::pair<float, const FireSource*>> lit,
                         float dt,
                         std::vector<WorldSound>& out) {
    if (std::isfinite(dt) && dt > 0.0f)
        m_clock += dt;
    std::map<std::uint64_t, double> next;
    for (const auto& [distance, source] : lit) {
        const bool burning = source->phase == FirePhase::Burning;
        if (distance > kCrackleRangeM || (!burning && source->embers <= 0.0f))
            continue;
        const float strength =
            burning ? std::max(0.2f, Unit(source->heat > 0.0f ? source->heat : source->fuel))
                    : 0.3f * Unit(source->embers);
        const auto old = m_next_snap.find(source->key);
        double due = old != m_next_snap.end() ? old->second : m_clock + kCracklePauseS;
        if (dt > 0.0f && due <= m_clock) {
            const auto draw = [&, count = std::llround(due * 1000.0)](std::uint64_t what) {
                return Fraction(Id(kSnapSalt, source->key, count, what));
            };
            const bool pop = draw(0) < kPopOdds;
            const glm::vec3 off(draw(1) - 0.5f, 0.3f * draw(2), draw(3) - 0.5f);
            // Most snaps are small.
            const float loud = strength * (0.25f + 0.75f * draw(4) * draw(4));
            out.push_back(Named(pop ? "fire_pop" : "fire_crackle",
                                source->position + off * kFireWideM,
                                loud,
                                source->moisture));
            const float wait =
                draw(5) < kTogetherOdds
                    ? 0.04f + 0.18f * draw(6)
                    : 0.15f - kCracklePauseS / (0.5f + strength) * std::log(1.0f - draw(6));
            due = m_clock + std::min(wait, kLongestPauseS);
        }
        next.emplace(source->key, due);
    }
    m_next_snap = std::move(next);
}

} // namespace Luminumbra::Client::Audio
