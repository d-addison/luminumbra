#include "PhysicalMaterial.h"

#include "../authoring/PrefabDigest.h"
#include "../core/JsonCompare.h"
#include "../persistence/SavedInputLimits.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace Luminumbra::Materials {
namespace {
using Json = nlohmann::json;
using Luminumbra::Core::JsonEquals;

[[noreturn]] void Refuse(const std::string& path, const std::string& what) {
    throw std::invalid_argument("physical materials: " + path + ": " + what);
}

void Require(bool condition, const std::string& path, const char* what) {
    if (!condition)
        Refuse(path, what);
}

// Closed object: exactly these keys, no more, no fewer.
const Json&
Object(const Json& value, const std::string& path, std::initializer_list<const char*> keys) {
    Require(value.is_object(), path, "expected an object");
    for (const auto& item : value.items()) {
        const bool known = std::any_of(
            keys.begin(), keys.end(), [&](const char* key) { return item.key() == key; });
        if (!known)
            Refuse(path, "unknown key " + item.key());
    }
    for (const char* key : keys)
        if (!value.contains(key))
            Refuse(path, std::string("missing key ") + key);
    return value;
}

double
Number(const Json& value, const std::string& path, double lo, double hi, bool exclusiveLo = false) {
    Require(value.is_number(), path, "expected a number");
    const double number = value.get<double>();
    Require(std::isfinite(number), path, "expected a finite number");
    Require(exclusiveLo ? number > lo : number >= lo, path, "value below range");
    Require(number <= hi, path, "value above range");
    return number;
}

std::uint32_t
Count(const Json& value, const std::string& path, std::uint32_t lo, std::uint32_t hi) {
    Require(value.is_number_unsigned(), path, "expected an unsigned integer");
    const auto number = value.get<std::uint64_t>();
    Require(number >= lo && number <= hi, path, "value out of range");
    return static_cast<std::uint32_t>(number);
}

std::string Id(const Json& value, const std::string& path) {
    Require(value.is_string(), path, "expected a string");
    auto text = value.get<std::string>();
    Require(IsPhysicalMaterialId(text), path, "identifier must match ^[a-z][a-z0-9_]{0,63}$");
    return text;
}

BandValues Bands(const Json& value, const std::string& path) {
    Require(
        value.is_array() && value.size() == kAcousticBandCount, path, "expected three band values");
    BandValues out{};
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<float>(Number(value[i], path + "/" + std::to_string(i), 0.0, 1.0));
    return out;
}

SoundBinding Sound(const Json& value, const std::string& path) {
    Object(value, path, {"event", "fallback"});
    SoundBinding sound;
    sound.event = Id(value.at("event"), path + "/event");
    const Json& fallback = value.at("fallback");
    Object(fallback, path + "/fallback", {"event", "gain_db", "pitch_ratio"});
    sound.fallback.event = Id(fallback.at("event"), path + "/fallback/event");
    sound.fallback.gainDb =
        static_cast<float>(Number(fallback.at("gain_db"), path + "/fallback/gain_db", -24.0, 6.0));
    sound.fallback.pitchRatio = static_cast<float>(
        Number(fallback.at("pitch_ratio"), path + "/fallback/pitch_ratio", 0.5, 2.0));
    return sound;
}

AcousticClass Class(const Json& value, const std::string& path) {
    Require(value.is_string(), path, "expected a string");
    const auto name = value.get<std::string>();
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(AcousticClass::Count); ++i)
        if (name == AcousticClassName(static_cast<AcousticClass>(i)))
            return static_cast<AcousticClass>(i);
    Refuse(path, "unknown acoustic class " + name);
}

void CheckBands(const Json& bands) {
    constexpr std::string_view kNames[kAcousticBandCount] = {"low", "mid", "high"};
    constexpr std::uint32_t kRange[kAcousticBandCount][2] = {{0, 800}, {800, 8000}, {8000, 24000}};
    constexpr std::uint32_t kReference[kAcousticBandCount] = {400, 2500, 15000};
    Require(bands.is_array() && bands.size() == kAcousticBandCount,
            "/acoustic_bands",
            "expected exactly three bands");
    for (std::size_t i = 0; i < kAcousticBandCount; ++i) {
        const std::string path = "/acoustic_bands/" + std::to_string(i);
        const Json& band = bands[i];
        Object(band, path, {"name", "range_hz", "reference_hz"});
        Require(JsonEquals(band.at("name"), kNames[i]), path + "/name", "unexpected band");
        const auto& range = band.at("range_hz");
        Require(range.is_array() && range.size() == 2, path + "/range_hz", "expected [low, high]");
        Require(Count(range[0], path + "/range_hz/0", 0, 24000) == kRange[i][0] &&
                    Count(range[1], path + "/range_hz/1", 0, 24000) == kRange[i][1],
                path + "/range_hz",
                "band edges differ from the fixed set");
        Require(Count(band.at("reference_hz"), path + "/reference_hz", 1, 24000) == kReference[i],
                path + "/reference_hz",
                "band reference differs from the fixed set");
    }
}

PhysicalMaterial Material(const Json& value, const std::string& path) {
    Object(value,
           path,
           {"id",
            "physics",
            "audio",
            "acoustics",
            "burn",
            "wetness",
            "break_energy_j",
            "albedo_linear_luminance",
            "decal_class",
            "transparent",
            "translucency"});
    PhysicalMaterial m;
    m.id = Id(value.at("id"), path + "/id");

    const Json& physics = value.at("physics");
    Object(physics, path + "/physics", {"friction", "restitution", "density_kg_m3"});
    m.friction =
        static_cast<float>(Number(physics.at("friction"), path + "/physics/friction", 0.0, 2.0));
    m.restitution = static_cast<float>(
        Number(physics.at("restitution"), path + "/physics/restitution", 0.0, 1.0));
    m.densityKgM3 = static_cast<float>(
        Number(physics.at("density_kg_m3"), path + "/physics/density_kg_m3", 0.0, 25000.0, true));

    const Json& audio = value.at("audio");
    Object(audio, path + "/audio", {"acoustic_class", "footstep", "impact", "scrape"});
    m.acousticClass = Class(audio.at("acoustic_class"), path + "/audio/acoustic_class");
    m.footstep = Sound(audio.at("footstep"), path + "/audio/footstep");
    m.impact = Sound(audio.at("impact"), path + "/audio/impact");
    m.scrape = Sound(audio.at("scrape"), path + "/audio/scrape");

    const Json& acoustics = value.at("acoustics");
    Object(acoustics, path + "/acoustics", {"absorption", "scattering", "transmission"});
    m.absorption = Bands(acoustics.at("absorption"), path + "/acoustics/absorption");
    m.scattering = Bands(acoustics.at("scattering"), path + "/acoustics/scattering");
    m.transmission = Bands(acoustics.at("transmission"), path + "/acoustics/transmission");

    const auto& burn = value.at("burn");
    Require(burn.is_object() && burn.contains("flammable") && burn.at("flammable").is_boolean(),
            path + "/burn",
            "expected flammable boolean");
    if (burn.at("flammable").get<bool>()) {
        Object(burn,
               path + "/burn",
               {"flammable", "fuel_milli", "moisture_milli", "burn_ticks", "ignition_radius_m"});
        m.burn.flammable = true;
        m.burn.fuelMilli = static_cast<std::uint16_t>(
            Count(burn.at("fuel_milli"), path + "/burn/fuel_milli", 1, 1000));
        m.burn.moistureMilli = static_cast<std::uint16_t>(
            Count(burn.at("moisture_milli"), path + "/burn/moisture_milli", 0, 1000));
        m.burn.burnTicks = Count(burn.at("burn_ticks"), path + "/burn/burn_ticks", 1, 1000000);
        m.burn.ignitionRadiusM = static_cast<float>(Number(
            burn.at("ignition_radius_m"), path + "/burn/ignition_radius_m", 0.0, 50.0, true));
    } else {
        Object(burn, path + "/burn", {"flammable"});
    }

    const Json& wet = value.at("wetness");
    if (wet.contains("retention")) {
        Object(wet,
               path + "/wetness",
               {"darkening", "roughness_delta", "drying_rate_per_s", "retention"});
        m.wetness.retention =
            static_cast<float>(Number(wet.at("retention"), path + "/wetness/retention", 0.0, 1.0));
    } else {
        Object(wet, path + "/wetness", {"darkening", "roughness_delta", "drying_rate_per_s"});
    }
    m.wetness.darkening =
        static_cast<float>(Number(wet.at("darkening"), path + "/wetness/darkening", 0.0, 1.0));
    m.wetness.roughnessDelta = static_cast<float>(
        Number(wet.at("roughness_delta"), path + "/wetness/roughness_delta", -1.0, 1.0));
    m.wetness.dryingRatePerS = static_cast<float>(
        Number(wet.at("drying_rate_per_s"), path + "/wetness/drying_rate_per_s", 0.0, 1.0, true));

    m.breakEnergyJ = static_cast<float>(
        Number(value.at("break_energy_j"), path + "/break_energy_j", 0.0, 1.0e7, true));
    const auto& albedo = value.at("albedo_linear_luminance");
    Require(albedo.is_array() && albedo.size() == 2,
            path + "/albedo_linear_luminance",
            "expected [min, max]");
    m.albedoMin =
        static_cast<float>(Number(albedo[0], path + "/albedo_linear_luminance/0", 0.0, 1.0));
    m.albedoMax =
        static_cast<float>(Number(albedo[1], path + "/albedo_linear_luminance/1", 0.0, 1.0));
    Require(m.albedoMin <= m.albedoMax, path + "/albedo_linear_luminance", "min exceeds max");
    m.decalClass = Id(value.at("decal_class"), path + "/decal_class");
    Require(value.at("transparent").is_boolean(), path + "/transparent", "expected a boolean");
    m.transparent = value.at("transparent").get<bool>();
    m.translucency =
        static_cast<float>(Number(value.at("translucency"), path + "/translucency", 0.0, 1.0));
    return m;
}
// JSON's default object parser keeps the last duplicate key; a registry must refuse it.
Json ParseUniqueKeys(std::string_view bytes) {
    if (!Persistence::SavedInputLimits::JsonDepthAllowed(bytes))
        throw std::invalid_argument("JSON nesting depth exceeds shared limit");
    std::vector<std::set<std::string>> keys;
    bool duplicate = false;
    auto callback = [&](int, Json::parse_event_t event, Json& value) {
        if (event == Json::parse_event_t::object_start)
            keys.emplace_back();
        else if (event == Json::parse_event_t::key)
            duplicate |= !keys.back().insert(value.get<std::string>()).second;
        else if (event == Json::parse_event_t::object_end)
            keys.pop_back();
        return true;
    };
    auto document = Json::parse(bytes.begin(), bytes.end(), callback);
    if (duplicate)
        throw std::invalid_argument("duplicate JSON key");
    return document;
}
} // namespace

std::string_view AcousticClassName(AcousticClass value) {
    switch (value) {
        case AcousticClass::Wood:
            return "wood";
        case AcousticClass::Stone:
            return "stone";
        case AcousticClass::Ceramic:
            return "ceramic";
        case AcousticClass::Metal:
            return "metal";
        case AcousticClass::Glass:
            return "glass";
        case AcousticClass::HardOrganic:
            return "hard_organic";
        case AcousticClass::SoftOrganic:
            return "soft_organic";
        case AcousticClass::Earth:
            return "earth";
        case AcousticClass::Count:
            break;
    }
    return "";
}

bool IsPhysicalMaterialId(std::string_view id) {
    if (id.empty() || id.size() > 64 || id.front() < 'a' || id.front() > 'z')
        return false;
    return std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

PhysicalMaterialRegistry PhysicalMaterialRegistry::Parse(std::string_view bytes) {
    if (bytes.empty() || bytes.size() > kMaxPhysicalMaterialBytes)
        Refuse("/", "empty or oversized document");
    if (bytes.find('\0') != std::string_view::npos)
        Refuse("/", "embedded zero byte");
    Json document;
    try {
        document = ParseUniqueKeys(bytes);
    } catch (const Json::exception& error) {
        Refuse("/", error.what());
    }
    Object(document,
           "",
           {"schema",
            "summary",
            "acoustic_bands",
            "break_energy_reference_mass_kg",
            "reference_sources",
            "materials"});
    Require(JsonEquals(document.at("schema"), kPhysicalMaterialsSchema),
            "/schema",
            "unsupported schema");
    Require(document.at("summary").is_string() &&
                !document.at("summary").get<std::string>().empty(),
            "/summary",
            "expected text");
    CheckBands(document.at("acoustic_bands"));
    Require(document.at("break_energy_reference_mass_kg").is_number_unsigned() &&
                document.at("break_energy_reference_mass_kg") == 1,
            "/break_energy_reference_mass_kg",
            "reference mass must be 1");
    const auto& sources = document.at("reference_sources");
    Require(sources.is_array() && !sources.empty(), "/reference_sources", "expected citations");
    for (const auto& source : sources)
        Require(source.is_string() && !source.get<std::string>().empty(),
                "/reference_sources",
                "expected text");

    const auto& list = document.at("materials");
    Require(list.is_array() && !list.empty() && list.size() <= kMaxPhysicalMaterials,
            "/materials",
            "expected 1 to 4096 materials");
    PhysicalMaterialRegistry registry;
    registry.m_materials.reserve(list.size());
    std::set<std::string> seen;
    for (std::size_t i = 0; i < list.size(); ++i) {
        auto material = Material(list[i], "/materials/" + std::to_string(i));
        Require(seen.insert(material.id).second,
                "/materials/" + std::to_string(i) + "/id",
                "duplicate material id");
        Require(registry.m_materials.empty() || registry.m_materials.back().id < material.id,
                "/materials/" + std::to_string(i) + "/id",
                "materials must be sorted by id");
        registry.m_materials.push_back(std::move(material));
    }
    const auto canonical = document.dump();
    registry.m_digest = Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size()});
    return registry;
}

PhysicalMaterialRegistry PhysicalMaterialRegistry::LoadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::invalid_argument("physical materials: cannot open registry file");
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    return Parse(bytes);
}

const PhysicalMaterial* PhysicalMaterialRegistry::Find(std::string_view id) const {
    const auto it = std::lower_bound(
        m_materials.begin(),
        m_materials.end(),
        id,
        [](const PhysicalMaterial& m, std::string_view key) { return m.id < key; });
    return it != m_materials.end() && it->id == id ? &*it : nullptr;
}

std::optional<Components::CombustibleComponent> CombustibleSeed(const PhysicalMaterial& material) {
    if (!material.burn.flammable)
        return std::nullopt;
    Components::CombustibleComponent seed;
    seed.fuel_milli = material.burn.fuelMilli;
    seed.moisture_milli = material.burn.moistureMilli;
    seed.burn_ticks_remaining = material.burn.burnTicks;
    seed.ignition_radius = material.burn.ignitionRadiusM;
    seed.set_state(Components::BurnState::Unburnt);
    return seed;
}

float MassKg(const PhysicalMaterial& material, float volumeM3) {
    return material.densityKgM3 * volumeM3;
}
} // namespace Luminumbra::Materials
