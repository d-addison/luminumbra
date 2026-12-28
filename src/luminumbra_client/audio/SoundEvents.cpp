#include "audio/SoundEvents.h"

#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Client::Audio {
namespace {

using Json = nlohmann::json;

// Levels are the per-source loudness of listening demo round 3, which the owner
// accepted, measured at its playback gain. Roles marked false were not in it.
constexpr std::array<RoleMix, kSoundRoleCount> kRoleMix{{
    {"wind", MixBus::Ambient, VoicePriority::kLow, -33.0f, true},
    {"foliage", MixBus::Ambient, VoicePriority::kAmbient, -40.0f, true},
    {"rain", MixBus::Ambient, VoicePriority::kLow, -27.0f, true},
    {"rain_drops", MixBus::Ambient, VoicePriority::kAmbient, -32.5f, true},
    {"thunder", MixBus::Events, VoicePriority::kHigh, -25.0f, true},
    {"insects", MixBus::Ambient, VoicePriority::kAmbient, -39.0f, true},
    {"birds", MixBus::Ambient, VoicePriority::kLow, -32.0f, true},
    {"creature", MixBus::Sfx, VoicePriority::kNormal, -29.5f, true},
    {"footstep", MixBus::Sfx, VoicePriority::kNormal, -29.5f, true},
    {"impact", MixBus::Sfx, VoicePriority::kHigh, -24.0f, true},
    {"strain", MixBus::Sfx, VoicePriority::kHigh, -27.0f, true},
    {"debris", MixBus::Sfx, VoicePriority::kLow, -37.0f, true},
    {"fire", MixBus::Ambient, VoicePriority::kNormal, -30.0f, true},
    {"drip", MixBus::Ambient, VoicePriority::kLow, -39.0f, true},
    {"water", MixBus::Ambient, VoicePriority::kLow, -47.0f, true},
    {"room_air", MixBus::Ambient, VoicePriority::kLow, -38.0f, true},
    {"magic", MixBus::Events, VoicePriority::kNormal, -35.0f, true},
    {"interface", MixBus::Ui, VoicePriority::kAlert, -30.0f, false},
    {"voice", MixBus::Dialogue, VoicePriority::kDialogue, -24.0f, false},
    {"music", MixBus::Music, VoicePriority::kHigh, -30.0f, false},
}};

constexpr std::array<std::string_view, kMixBusCount> kBusNames{
    "music", "ambient", "sfx", "events", "ui", "dialogue"};
constexpr std::array<std::string_view, kSoundParameterCount> kParameterNames{
    "intensity", "wetness", "wear", "cover"};

[[noreturn]] void Fail(const std::string& where, const std::string& why) {
    throw std::invalid_argument("sound events: " + where + ": " + why);
}

class Reader {
public:
    Reader(const Json& json, std::string where, std::initializer_list<std::string_view> known)
        : m_json(json)
        , m_where(std::move(where)) {
        if (!json.is_object())
            Fail(m_where, "must be an object");
        for (const auto& item : json.items())
            if (std::ranges::find(known, item.key()) == known.end())
                Fail(m_where, "unknown field '" + item.key() + "'");
    }

    [[nodiscard]] const std::string& where() const {
        return m_where;
    }
    [[nodiscard]] const Json* Get(const char* key) const {
        const auto it = m_json.find(key);
        return it == m_json.end() ? nullptr : &*it;
    }
    [[nodiscard]] float Number(const char* key, float fallback, float low, float high) const {
        const Json* value = Get(key);
        return value ? Checked(*value, m_where + "." + key, low, high) : fallback;
    }
    [[nodiscard]] bool Flag(const char* key, bool fallback) const {
        const Json* value = Get(key);
        if (value && !value->is_boolean())
            Fail(m_where + "." + key, "must be true or false");
        return value ? value->get<bool>() : fallback;
    }
    [[nodiscard]] std::string Text(const char* key) const {
        const Json* value = Get(key);
        if (!value || !value->is_string())
            Fail(m_where + "." + key, "must be a string");
        return value->get<std::string>();
    }
    [[nodiscard]] static float
    Checked(const Json& value, const std::string& where, float low, float high) {
        const auto bad = [&] {
            Fail(where,
                 "must be a number from " + std::to_string(low) + " to " + std::to_string(high));
        };
        if (!value.is_number())
            bad();
        const double number = value.get<double>();
        if (!std::isfinite(number) ||
            number < static_cast<double>(std::numeric_limits<float>::lowest()) ||
            number > static_cast<double>(std::numeric_limits<float>::max()))
            bad();
        const float result = static_cast<float>(number);
        if (!std::isfinite(result) || !(result >= low && result <= high))
            bad();
        return result;
    }

private:
    const Json& m_json;
    std::string m_where;
};

SoundCurve ParseCurve(const Reader& reader, const char* key, float low, float high) {
    SoundCurve curve;
    const Json* json = reader.Get(key);
    if (!json)
        return curve;
    const std::string where = reader.where() + "." + key;
    if (!json->is_array() || json->empty() || json->size() > SoundCurve::kMaxPoints)
        Fail(where, "must list 1 to 8 [position, value] pairs");
    for (const Json& point : *json) {
        if (!point.is_array() || point.size() != 2)
            Fail(where, "must list 1 to 8 [position, value] pairs");
        const float x = Reader::Checked(point[0], where, 0.0f, 1.0f);
        if (curve.count > 0 && x <= curve.points[curve.count - 1].x)
            Fail(where, "positions must rise");
        curve.points[curve.count++] = {x, Reader::Checked(point[1], where, low, high)};
    }
    return curve;
}

bool SafePath(const std::string& path) {
    if (path.empty() || path.size() > 240 || path.front() == '/' ||
        path.find_first_of("\\:") != std::string::npos)
        return false;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view part(path.data() + start, end - start);
        if (part.empty() || part == "." || part == "..")
            return false;
        start = end + 1;
    }
    return true;
}

SynthSpec ParseSynth(const Json& json, const std::string& where) {
    const Reader reader(json,
                        where,
                        {"kind",
                         "low_hz",
                         "high_hz",
                         "gust_depth",
                         "gust_hz",
                         "modes",
                         "noise",
                         "noise_decay_s",
                         "rate_hz",
                         "decay_s"});
    SynthSpec spec;
    const std::string kind = reader.Text("kind");
    spec.low_hz = reader.Number("low_hz", spec.low_hz, 20.0f, 20'000.0f);
    spec.high_hz = reader.Number("high_hz", spec.high_hz, 20.0f, 20'000.0f);
    if (spec.low_hz >= spec.high_hz)
        Fail(where, "low_hz must be below high_hz");
    spec.gust_depth = reader.Number("gust_depth", spec.gust_depth, 0.0f, 1.0f);
    spec.gust_hz = reader.Number("gust_hz", spec.gust_hz, 0.01f, 10.0f);
    spec.noise = reader.Number("noise", spec.noise, 0.0f, 1.0f);
    spec.noise_decay_s = reader.Number("noise_decay_s", spec.noise_decay_s, 0.001f, 1.0f);
    spec.rate_hz = reader.Number("rate_hz", spec.rate_hz, 0.0f, 400.0f);
    spec.decay_s = reader.Number("decay_s", spec.decay_s, 0.001f, 1.0f);
    if (const Json* modes = reader.Get("modes")) {
        if (!modes->is_array() || modes->size() > SynthSpec::kMaxModes)
            Fail(where + ".modes", "must list at most 12 modes");
        for (const Json& mode : *modes) {
            const Reader fields(mode, where + ".modes", {"hz", "decay_s", "gain"});
            spec.modes[spec.mode_count++] = {fields.Number("hz", 0.0f, 20.0f, 20'000.0f),
                                             fields.Number("decay_s", 0.1f, 0.001f, 10.0f),
                                             fields.Number("gain", 1.0f, 0.0f, 1.0f)};
            if (spec.modes[spec.mode_count - 1].hz == 0.0f)
                Fail(where + ".modes", "every mode needs hz");
        }
    }
    if (kind == "noise") {
        spec.kind = SynthKind::Noise;
    } else if (kind == "impact") {
        spec.kind = SynthKind::Impact;
        if (spec.mode_count == 0 && spec.noise == 0.0f)
            Fail(where, "an impact needs modes or noise");
    } else if (kind == "drops") {
        spec.kind = SynthKind::Drops;
        if (spec.rate_hz <= 0.0f)
            Fail(where, "drops need rate_hz");
    } else {
        Fail(where + ".kind", "must be noise, impact or drops");
    }
    return spec;
}

SoundLayer ParseLayer(const Json& json, const std::string& where, std::vector<std::string>& paths) {
    const Reader reader(json,
                        where,
                        {"clips",
                         "synth",
                         "gain_db",
                         "gain_jitter_db",
                         "pitch_jitter",
                         "delay_s",
                         "loop",
                         "loop_crossfade_s",
                         "intensity",
                         "wetness",
                         "wear",
                         "cover"});
    SoundLayer layer;
    const Json* clips = reader.Get("clips");
    const Json* synth = reader.Get("synth");
    if ((clips != nullptr) == (synth != nullptr))
        Fail(where, "needs either clips or synth");
    if (clips) {
        if (!clips->is_array() || clips->empty() || clips->size() > kMaxLayerClips)
            Fail(where + ".clips", "must list 1 to 64 files");
        for (const Json& clip : *clips) {
            if (!clip.is_string() || !SafePath(clip.get<std::string>()))
                Fail(where + ".clips", "must be relative paths inside the data folder");
            const auto path = clip.get<std::string>();
            const auto found = std::ranges::find(paths, path);
            const auto index = static_cast<std::uint32_t>(found - paths.begin());
            if (found == paths.end())
                paths.push_back(path);
            if (std::ranges::find(layer.clips, index) != layer.clips.end())
                Fail(where + ".clips", "lists '" + path + "' twice");
            layer.clips.push_back(index);
        }
    } else {
        layer.synth = ParseSynth(*synth, where + ".synth");
    }
    layer.gain_db = reader.Number("gain_db", 0.0f, -60.0f, 12.0f);
    layer.gain_jitter_db = reader.Number("gain_jitter_db", 0.0f, 0.0f, 12.0f);
    layer.pitch_jitter = reader.Number("pitch_jitter", 0.0f, 0.0f, 12.0f);
    layer.loop = reader.Flag("loop", false);
    layer.loop_crossfade_s =
        reader.Number("loop_crossfade_s", layer.loop ? 0.25f : 0.0f, 0.0f, 10.0f);
    if (const Json* delay = reader.Get("delay_s")) {
        if (!delay->is_array() || delay->size() != 2)
            Fail(where + ".delay_s", "must be [shortest, longest]");
        layer.delay_min_s = Reader::Checked((*delay)[0], where + ".delay_s", 0.0f, 10.0f);
        layer.delay_max_s =
            Reader::Checked((*delay)[1], where + ".delay_s", layer.delay_min_s, 10.0f);
    }
    if (layer.synth.kind == SynthKind::Impact && layer.loop)
        Fail(where, "an impact cannot loop");
    if (layer.synth.kind == SynthKind::Noise || layer.synth.kind == SynthKind::Drops)
        layer.loop = true;
    for (std::size_t p = 0; p < kSoundParameterCount; ++p) {
        const std::string key(kParameterNames[p]);
        const Json* modulation = reader.Get(key.c_str());
        if (!modulation)
            continue;
        const Reader fields(*modulation, where + "." + key, {"gain_db", "pitch", "lowpass_hz"});
        layer.modulation[p] = {ParseCurve(fields, "gain_db", -90.0f, 24.0f),
                               ParseCurve(fields, "pitch", 0.25f, 4.0f),
                               ParseCurve(fields, "lowpass_hz", 20.0f, kOpenLowpassHz)};
    }
    return layer;
}

SoundEvent ParseEvent(const std::string& name, const Json& json, std::vector<std::string>& paths) {
    if (!Materials::IsPhysicalMaterialId(name))
        Fail(name, "event names use a-z, 0-9 and _");
    const Reader reader(json,
                        name,
                        {"role",
                         "bus",
                         "priority",
                         "level_lufs",
                         "spatial",
                         "min_distance_m",
                         "max_distance_m",
                         "radius_m",
                         "reverb_send",
                         "surrounds",
                         "fade_in_s",
                         "fade_out_s",
                         "start_above",
                         "stop_below",
                         "max_instances",
                         "min_interval_s",
                         "duck_beds_db",
                         "no_recording",
                         "layers"});
    SoundEvent event;
    event.name = name;
    const std::string role = reader.Text("role");
    const auto mix = std::ranges::find(kRoleMix, role, &RoleMix::name);
    if (mix == kRoleMix.end())
        Fail(name + ".role", "unknown role '" + role + "'");
    event.role = static_cast<SoundRole>(mix - kRoleMix.begin());
    event.bus = mix->bus;
    if (reader.Get("bus")) {
        const std::string bus = reader.Text("bus");
        const auto found = std::ranges::find(kBusNames, bus);
        if (found == kBusNames.end())
            Fail(name + ".bus", "unknown bus '" + bus + "'");
        event.bus = static_cast<MixBus>(found - kBusNames.begin());
    }
    event.priority = static_cast<std::uint8_t>(
        reader.Number("priority", static_cast<float>(mix->priority), 0.0f, 255.0f));
    event.level_lufs = reader.Number("level_lufs", mix->level_lufs, -70.0f, -14.0f);
    event.spatial = reader.Flag("spatial", event.bus != MixBus::Music && event.bus != MixBus::Ui);
    event.min_distance_m = reader.Number("min_distance_m", 1.0f, 0.1f, 1'000.0f);
    event.max_distance_m = reader.Number("max_distance_m", 60.0f, 0.2f, 20'000.0f);
    if (event.max_distance_m <= event.min_distance_m)
        Fail(name, "max_distance_m must be above min_distance_m");
    event.radius_m = reader.Number("radius_m", 0.0f, 0.0f, 1'000.0f);
    event.reverb_send = reader.Number("reverb_send", 1.0f, 0.0f, 4.0f);
    event.surrounds = reader.Flag("surrounds", false);
    if (event.surrounds && !event.spatial)
        Fail(name, "surrounds needs a spatial event");
    event.fade_in_s = reader.Number("fade_in_s", 0.0f, 0.0f, 60.0f);
    event.fade_out_s = reader.Number("fade_out_s", 0.1f, 0.01f, 60.0f);
    event.start_above = reader.Number("start_above", 0.0f, 0.0f, 1.0f);
    event.stop_below = reader.Number("stop_below", 0.0f, 0.0f, 1.0f);
    if (event.stop_below > event.start_above)
        Fail(name, "stop_below must not be above start_above");
    event.max_instances =
        static_cast<std::uint32_t>(reader.Number("max_instances", 8.0f, 1.0f, 256.0f));
    event.min_interval_s = reader.Number("min_interval_s", 0.0f, 0.0f, 600.0f);
    event.duck_beds_db = reader.Number("duck_beds_db", 0.0f, -24.0f, 0.0f);
    const Json* layers = reader.Get("layers");
    event.awaits_recording = reader.Flag("no_recording", false);
    if (event.awaits_recording) {
        if (layers)
            Fail(name, "has layers, so no_recording must go");
        return event;
    }
    if (!layers || !layers->is_array() || layers->empty() || layers->size() > kMaxSoundLayers)
        Fail(name + ".layers", "must list 1 to 4 layers");
    for (std::size_t i = 0; i < layers->size(); ++i)
        event.layers.push_back(
            ParseLayer((*layers)[i], name + ".layers[" + std::to_string(i) + "]", paths));
    return event;
}

} // namespace

const RoleMix& DefaultRoleMix(SoundRole role) noexcept {
    return kRoleMix[std::min(static_cast<std::size_t>(role), kSoundRoleCount - 1)];
}

float SoundCurve::At(float x, float neutral) const noexcept {
    if (count == 0)
        return neutral;
    if (!(x > points[0].x))
        return points[0].y;
    for (std::size_t i = 1; i < count; ++i) {
        if (x < points[i].x) {
            const float t = (x - points[i - 1].x) / (points[i].x - points[i - 1].x);
            return points[i - 1].y + (points[i].y - points[i - 1].y) * t;
        }
    }
    return points[count - 1].y;
}

bool SoundEvent::Loops() const noexcept {
    return std::ranges::any_of(layers, &SoundLayer::loop);
}

SoundLibrary SoundLibrary::Parse(std::string_view text) {
    if (text.size() > kMaxSoundEventBytes)
        Fail("document", "is larger than 4 MiB");
    // nlohmann keeps the last of two equal keys, which would hide an event.
    std::vector<std::vector<std::string>> open_keys;
    const auto reject_duplicates = [&](int, Json::parse_event_t kind, Json& parsed) {
        if (kind == Json::parse_event_t::object_start) {
            open_keys.emplace_back();
        } else if (kind == Json::parse_event_t::object_end) {
            open_keys.pop_back();
        } else if (kind == Json::parse_event_t::key) {
            auto& keys = open_keys.back();
            const auto key = parsed.get<std::string>();
            if (std::ranges::find(keys, key) != keys.end())
                Fail("document", "field '" + key + "' appears twice");
            keys.push_back(key);
        }
        return true;
    };
    Json document;
    try {
        document = Json::parse(text, reject_duplicates);
    } catch (const Json::exception& error) {
        Fail("document", error.what());
    }
    const Reader reader(document, "document", {"schema", "summary", "events"});
    if (reader.Text("schema") != kSoundEventsSchema)
        Fail("schema", "must be " + std::string(kSoundEventsSchema));
    const Json* events = reader.Get("events");
    if (!events || !events->is_object() || events->size() > kMaxSoundEvents)
        Fail("events", "must be an object with at most 4096 events");
    SoundLibrary library;
    for (const auto& item : events->items()) // nlohmann iterates in ascending key order.
        library.m_events.push_back(ParseEvent(item.key(), item.value(), library.m_clip_paths));
    return library;
}

SoundLibrary SoundLibrary::Extended(SoundLibrary base,
                                    std::vector<SoundEvent> events,
                                    const std::vector<std::string>& paths) {
    if (base.m_events.size() + events.size() > kMaxSoundEvents)
        Fail("events", "would be more than 4096");
    const auto offset = static_cast<std::uint32_t>(base.m_clip_paths.size());
    for (SoundEvent& event : events) {
        if (event.name.empty() || base.Find(event.name))
            Fail(event.name, "is empty or already an event");
        for (SoundLayer& layer : event.layers) {
            for (std::uint32_t& clip : layer.clips) {
                if (clip >= paths.size())
                    Fail(event.name, "names a clip that is not in the new paths");
                clip += offset;
            }
        }
    }
    base.m_clip_paths.insert(base.m_clip_paths.end(), paths.begin(), paths.end());
    for (SoundEvent& event : events)
        base.m_events.push_back(std::move(event));
    std::ranges::sort(
        base.m_events, {}, [](const SoundEvent& event) { return std::string_view(event.name); });
    const auto same = std::ranges::adjacent_find(
        base.m_events, [](const SoundEvent& a, const SoundEvent& b) { return a.name == b.name; });
    if (same != base.m_events.end())
        Fail(same->name, "is given twice");
    return base;
}

std::optional<std::uint32_t> SoundLibrary::Find(std::string_view name) const {
    const auto it = std::ranges::lower_bound(
        m_events, name, {}, [](const SoundEvent& event) { return std::string_view(event.name); });
    if (it == m_events.end() || it->name != name)
        return std::nullopt;
    return static_cast<std::uint32_t>(it - m_events.begin());
}

std::optional<SoundLibrary::Resolved>
SoundLibrary::Resolve(const Materials::SoundBinding& binding) const {
    if (const auto event = Find(binding.event))
        return Resolved{.event = *event};
    if (const auto event = Find(binding.fallback.event))
        return Resolved{*event, binding.fallback.gainDb, binding.fallback.pitchRatio};
    return std::nullopt;
}

std::vector<std::string>
SoundLibrary::UnmappedMaterials(const Materials::PhysicalMaterialRegistry& materials) const {
    std::vector<std::string> missing;
    for (const auto& material : materials.Materials()) {
        if (!Resolve(material.footstep))
            missing.push_back(material.id + ".footstep");
        if (!Resolve(material.impact))
            missing.push_back(material.id + ".impact");
        if (!Resolve(material.scrape))
            missing.push_back(material.id + ".scrape");
    }
    return missing;
}

std::vector<std::string> SoundLibrary::AwaitingRecordings() const {
    std::vector<std::string> names;
    for (const auto& event : m_events)
        if (event.awaits_recording)
            names.push_back(event.name);
    return names;
}

} // namespace Luminumbra::Client::Audio
