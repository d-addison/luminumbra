#include "DecalStamps.h"

#include "../authoring/PrefabDigest.h"
#include "../core/JsonCompare.h"
#include "../persistence/SavedInputLimits.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>

namespace Luminumbra::Materials {
namespace {
using Json = nlohmann::json;

[[noreturn]] void Refuse(const std::string& path, const std::string& what) {
    throw std::invalid_argument("decal stamps: " + path + ": " + what);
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

float Number(const Json& value, const std::string& path, double lo, double hi) {
    Require(value.is_number(), path, "expected a number");
    const double number = value.get<double>();
    Require(std::isfinite(number), path, "expected a finite number");
    Require(number >= lo, path, "value below range");
    Require(number <= hi, path, "value above range");
    return static_cast<float>(number);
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

template<std::size_t N>
std::array<float, N> Floats(const Json& value, const std::string& path, double lo, double hi) {
    Require(value.is_array() && value.size() == N, path, "wrong element count");
    std::array<float, N> out{};
    for (std::size_t i = 0; i < N; ++i)
        out[i] = Number(value[i], path + "/" + std::to_string(i), lo, hi);
    return out;
}

StampLayer Layer(const Json& value, const std::string& path) {
    Require(value.is_string(), path, "expected a string");
    const auto name = value.get<std::string>();
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(StampLayer::Count); ++i)
        if (name == StampLayerName(static_cast<StampLayer>(i)))
            return static_cast<StampLayer>(i);
    Refuse(path, "unknown stamp layer " + name);
}

StampKind Kind(const Json& value, const std::string& path) {
    Require(value.is_string(), path, "expected a string");
    const auto name = value.get<std::string>();
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(StampKind::Count); ++i)
        if (name == StampKindName(static_cast<StampKind>(i)))
            return static_cast<StampKind>(i);
    Refuse(path, "unknown stamp kind " + name);
}

// JSON's default object parser keeps the last duplicate key; a manifest must refuse it.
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

DecalStamp Stamp(const Json& value,
                 const std::string& path,
                 const std::vector<std::string>& classes,
                 std::uint32_t cell) {
    Object(value,
           path,
           {"id",
            "kind",
            "layer",
            "receivers",
            "size_m",
            "depth_m",
            "tint",
            "opacity",
            "normal_strength",
            "roughness_delta",
            "angle_fade_deg",
            "edge_fade"});
    DecalStamp stamp;
    stamp.id = Id(value.at("id"), path + "/id");
    stamp.kind = Kind(value.at("kind"), path + "/kind");
    stamp.layer = Layer(value.at("layer"), path + "/layer");
    const auto& receivers = value.at("receivers");
    Require(receivers.is_array() && !receivers.empty() && receivers.size() <= classes.size(),
            path + "/receivers",
            "expected one or more declared classes");
    for (std::size_t i = 0; i < receivers.size(); ++i) {
        const auto name = Id(receivers[i], path + "/receivers/" + std::to_string(i));
        const auto it = std::find(classes.begin(), classes.end(), name);
        Require(it != classes.end(), path + "/receivers/" + std::to_string(i), "undeclared class");
        const auto bit = static_cast<std::uint16_t>(1u << (it - classes.begin()));
        Require((stamp.receiverMask & bit) == 0,
                path + "/receivers/" + std::to_string(i),
                "duplicate receiver class");
        stamp.receiverMask = static_cast<std::uint16_t>(stamp.receiverMask | bit);
    }
    stamp.sizeM = Floats<2>(value.at("size_m"), path + "/size_m", 0.005, 4.0);
    stamp.depthM = Number(value.at("depth_m"), path + "/depth_m", 0.005, 2.0);
    stamp.tint = Floats<3>(value.at("tint"), path + "/tint", 0.0, 4.0);
    stamp.opacity = Number(value.at("opacity"), path + "/opacity", 0.0, 1.0);
    stamp.normalStrength = Number(value.at("normal_strength"), path + "/normal_strength", 0.0, 4.0);
    stamp.roughnessDelta =
        Number(value.at("roughness_delta"), path + "/roughness_delta", -1.0, 1.0);
    const auto fade = Floats<2>(value.at("angle_fade_deg"), path + "/angle_fade_deg", 0.0, 90.0);
    Require(fade[0] < fade[1], path + "/angle_fade_deg", "start must be below end");
    stamp.angleFadeStartDeg = fade[0];
    stamp.angleFadeEndDeg = fade[1];
    stamp.edgeFade = Number(value.at("edge_fade"), path + "/edge_fade", 0.0, 0.5);
    stamp.cell = cell;
    return stamp;
}

StampVec3 Normalized(const StampVec3& v, const std::string& path) {
    const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    Require(length >= 1.0e-3f, path, "direction must not be zero");
    return {v[0] / length, v[1] / length, v[2] / length};
}

StampSlot Slot(const Json& value, const std::string& path, const std::vector<DecalStamp>& stamps) {
    Object(value,
           path,
           {"id", "stamps", "anchor", "normal", "jitter_m", "roll_deg", "chance_milli", "state"});
    StampSlot slot;
    slot.id = Id(value.at("id"), path + "/id");
    const auto& choices = value.at("stamps");
    Require(choices.is_array() && !choices.empty() && choices.size() <= kMaxStampChoicesPerSlot,
            path + "/stamps",
            "expected 1 to 8 stamp ids");
    for (std::size_t i = 0; i < choices.size(); ++i) {
        const auto name = Id(choices[i], path + "/stamps/" + std::to_string(i));
        const auto it = std::find_if(
            stamps.begin(), stamps.end(), [&](const DecalStamp& s) { return s.id == name; });
        Require(it != stamps.end(), path + "/stamps/" + std::to_string(i), "unknown stamp");
        const auto index = static_cast<std::uint32_t>(it - stamps.begin());
        Require(std::find(slot.stampIndices.begin(), slot.stampIndices.end(), index) ==
                    slot.stampIndices.end(),
                path + "/stamps/" + std::to_string(i),
                "duplicate stamp choice");
        slot.stampIndices.push_back(index);
    }
    slot.anchor = Floats<3>(value.at("anchor"), path + "/anchor", -64.0, 64.0);
    slot.normal =
        Normalized(Floats<3>(value.at("normal"), path + "/normal", -1.0, 1.0), path + "/normal");
    slot.jitterM = Floats<2>(value.at("jitter_m"), path + "/jitter_m", 0.0, 8.0);
    slot.rollDeg = Floats<2>(value.at("roll_deg"), path + "/roll_deg", -180.0, 180.0);
    Require(slot.rollDeg[0] <= slot.rollDeg[1], path + "/roll_deg", "min exceeds max");
    slot.chanceMilli = static_cast<std::uint16_t>(
        Count(value.at("chance_milli"), path + "/chance_milli", 0, 1000));
    const auto& state = value.at("state");
    Require(state.is_string(), path + "/state", "expected a string");
    slot.state = state.get<std::string>();
    Require(slot.state.empty() || IsPhysicalMaterialId(slot.state),
            path + "/state",
            "state must be empty or an identifier");
    return slot;
}

// splitmix64 finalizer: portable integer arithmetic only.
std::uint64_t Mix(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

std::uint64_t Fnv1a(std::string_view text) {
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (const char c : text)
        hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3ull;
    return hash;
}

// Uniform in [0, 1): 24 random bits are exact in a float.
float Unit(std::uint64_t bits) {
    return static_cast<float>(bits >> 40) * (1.0f / 16777216.0f);
}

StampVec3 Cross(const StampVec3& a, const StampVec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

StampVec3 Normalize(const StampVec3& v) {
    const float length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    return {v[0] / length, v[1] / length, v[2] / length};
}

constexpr float kDegToRad = 0.017453292519943295f;
} // namespace

std::string_view StampLayerName(StampLayer value) {
    switch (value) {
        case StampLayer::Maker:
            return "maker";
        case StampLayer::Trade:
            return "trade";
        case StampLayer::Damage:
            return "damage";
        case StampLayer::Repair:
            return "repair";
        case StampLayer::Count:
            break;
    }
    return "";
}

std::string_view StampKindName(StampKind value) {
    switch (value) {
        case StampKind::MakerMark:
            return "maker_mark";
        case StampKind::Glyph:
            return "glyph";
        case StampKind::Crack:
            return "crack";
        case StampKind::Repair:
            return "repair";
        case StampKind::Scorch:
            return "scorch";
        case StampKind::Splatter:
            return "splatter";
        case StampKind::Bootprint:
            return "bootprint";
        case StampKind::Pawprint:
            return "pawprint";
        case StampKind::Count:
            break;
    }
    return "";
}

DecalManifest DecalManifest::Parse(std::string_view bytes) {
    if (bytes.empty() || bytes.size() > kMaxDecalManifestBytes)
        Refuse("/", "empty or oversized document");
    if (bytes.find('\0') != std::string_view::npos)
        Refuse("/", "embedded zero byte");
    Json document;
    try {
        document = ParseUniqueKeys(bytes);
    } catch (const Json::exception& error) {
        Refuse("/", error.what());
    }
    Object(document, "", {"schema", "summary", "classes", "atlas", "stamps", "rules"});
    Require(::Luminumbra::Core::JsonEquals(document.at("schema"), kDecalStampsSchema),
            "/schema",
            "unsupported schema");
    Require(document.at("summary").is_string() &&
                !document.at("summary").get<std::string>().empty(),
            "/summary",
            "expected text");

    DecalManifest manifest;
    const auto& classes = document.at("classes");
    Require(classes.is_array() && !classes.empty() && classes.size() <= kMaxDecalClasses,
            "/classes",
            "expected 1 to 16 classes");
    for (std::size_t i = 0; i < classes.size(); ++i) {
        auto name = Id(classes[i], "/classes/" + std::to_string(i));
        Require(manifest.m_classes.empty() || manifest.m_classes.back() < name,
                "/classes/" + std::to_string(i),
                "classes must be sorted and unique");
        manifest.m_classes.push_back(std::move(name));
    }

    const auto& atlas = document.at("atlas");
    Object(atlas, "/atlas", {"cell_px", "columns"});
    manifest.m_atlas.cellPx =
        Count(atlas.at("cell_px"), "/atlas/cell_px", kMinAtlasCellPx, kMaxAtlasCellPx);
    manifest.m_atlas.columns = Count(atlas.at("columns"), "/atlas/columns", 1, kMaxAtlasColumns);
    Require((manifest.m_atlas.cellPx & (manifest.m_atlas.cellPx - 1)) == 0,
            "/atlas/cell_px",
            "cell size must be a power of two");

    const auto& stamps = document.at("stamps");
    Require(stamps.is_array() && !stamps.empty() && stamps.size() <= kMaxDecalStamps,
            "/stamps",
            "expected 1 to 64 stamps");
    Require(stamps.size() <=
                static_cast<std::size_t>(manifest.m_atlas.columns) * manifest.m_atlas.columns,
            "/stamps",
            "more stamps than atlas cells");
    for (std::size_t i = 0; i < stamps.size(); ++i) {
        const std::string path = "/stamps/" + std::to_string(i);
        auto stamp = Stamp(stamps[i], path, manifest.m_classes, static_cast<std::uint32_t>(i));
        Require(manifest.m_stamps.empty() || manifest.m_stamps.back().id < stamp.id,
                path + "/id",
                "stamps must be sorted by unique id");
        manifest.m_stamps.push_back(std::move(stamp));
    }

    const auto& rules = document.at("rules");
    Require(
        rules.is_array() && rules.size() <= kMaxStampRules, "/rules", "expected up to 256 rules");
    for (std::size_t i = 0; i < rules.size(); ++i) {
        const std::string path = "/rules/" + std::to_string(i);
        Object(rules[i], path, {"role", "slots"});
        StampRule rule;
        rule.role = Id(rules[i].at("role"), path + "/role");
        Require(manifest.m_rules.empty() || manifest.m_rules.back().role < rule.role,
                path + "/role",
                "rules must be sorted by unique role");
        const auto& slots = rules[i].at("slots");
        Require(slots.is_array() && !slots.empty() && slots.size() <= kMaxSlotsPerRule,
                path + "/slots",
                "expected 1 to 16 slots");
        std::set<std::string> seen;
        for (std::size_t s = 0; s < slots.size(); ++s) {
            auto slot = Slot(slots[s], path + "/slots/" + std::to_string(s), manifest.m_stamps);
            Require(seen.insert(slot.id).second,
                    path + "/slots/" + std::to_string(s) + "/id",
                    "duplicate slot id");
            rule.slots.push_back(std::move(slot));
        }
        manifest.m_rules.push_back(std::move(rule));
    }

    const auto canonical = document.dump();
    manifest.m_digest = Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size()});
    return manifest;
}

DecalManifest DecalManifest::LoadFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::invalid_argument("decal stamps: cannot open manifest file");
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    return Parse(bytes);
}

const DecalStamp* DecalManifest::FindStamp(std::string_view id) const {
    const auto it = std::lower_bound(
        m_stamps.begin(), m_stamps.end(), id, [](const DecalStamp& s, std::string_view key) {
            return s.id < key;
        });
    return it != m_stamps.end() && it->id == id ? &*it : nullptr;
}

const StampRule* DecalManifest::FindRule(std::string_view role) const {
    const auto it = std::lower_bound(
        m_rules.begin(), m_rules.end(), role, [](const StampRule& r, std::string_view key) {
            return r.role < key;
        });
    return it != m_rules.end() && it->role == role ? &*it : nullptr;
}

std::uint16_t DecalManifest::ClassBit(std::string_view decalClass) const {
    const auto it = std::lower_bound(m_classes.begin(), m_classes.end(), decalClass);
    if (it == m_classes.end() || *it != decalClass)
        return 0;
    return static_cast<std::uint16_t>(1u << (it - m_classes.begin()));
}

std::uint16_t ReceiverBitFor(const DecalManifest& manifest, const PhysicalMaterial& material) {
    return manifest.ClassBit(material.decalClass);
}

std::vector<std::string> UndeclaredReceiverClasses(const DecalManifest& manifest,
                                                   const PhysicalMaterialRegistry& registry) {
    std::vector<std::string> problems;
    for (const auto& material : registry.Materials())
        if (manifest.ClassBit(material.decalClass) == 0)
            problems.push_back("material " + material.id + " uses undeclared decal class " +
                               material.decalClass);
    return problems;
}

std::vector<PlacedStamp> PlaceStamps(const DecalManifest& manifest,
                                     std::string_view role,
                                     std::uint64_t seed,
                                     std::span<const std::string_view> activeStates,
                                     Props::StoryState story) {
    std::vector<PlacedStamp> placed;
    const StampRule* rule = manifest.FindRule(role);
    if (!rule)
        return placed;
    const std::uint64_t base = Mix(seed ^ Fnv1a(role));
    const auto stamps = manifest.Stamps();
    for (std::size_t s = 0; s < rule->slots.size() && placed.size() < kMaxStampsPerPart; ++s) {
        const StampSlot& slot = rule->slots[s];
        // Every random value has its own salt, so editing one field never shifts the others.
        const std::uint64_t slotKey = Mix(base ^ Fnv1a(slot.id));
        if (Mix(slotKey ^ 1u) % 1000u >= slot.chanceMilli)
            continue;
        const auto choice = static_cast<std::size_t>(Mix(slotKey ^ 2u) % slot.stampIndices.size());
        const DecalStamp& stamp = stamps[slot.stampIndices[choice]];
        const bool scorch = stamp.kind == StampKind::Scorch;
        const bool repair = stamp.layer == StampLayer::Repair;
        const bool damage = stamp.layer == StampLayer::Damage;
        const bool worn =
            slot.state == "worn" && damage && (scorch ? story.burn != 0 : story.damage != 0);
        const bool mended = slot.state == "repaired" && repair && story.damage != 0 &&
                            (story.flags & Props::StoryState::repaired);
        if (!slot.state.empty() && !worn && !mended &&
            std::find(activeStates.begin(), activeStates.end(), slot.state) == activeStates.end()) {
            continue;
        }

        const StampVec3 helper = std::fabs(slot.normal[1]) < 0.9f ? StampVec3{0.0f, 1.0f, 0.0f}
                                                                  : StampVec3{1.0f, 0.0f, 0.0f};
        const StampVec3 tangent = Normalize(Cross(helper, slot.normal));
        const StampVec3 bitangent = Cross(slot.normal, tangent);
        const float jx = (Unit(Mix(slotKey ^ 3u)) * 2.0f - 1.0f) * slot.jitterM[0];
        const float jy = (Unit(Mix(slotKey ^ 4u)) * 2.0f - 1.0f) * slot.jitterM[1];
        PlacedStamp out;
        out.stampIndex = slot.stampIndices[choice];
        out.slotIndex = static_cast<std::uint32_t>(s);
        out.layer = stamp.layer;
        for (std::size_t k = 0; k < 3; ++k)
            out.position[k] = slot.anchor[k] + tangent[k] * jx + bitangent[k] * jy;
        out.normal = slot.normal;
        const float roll =
            slot.rollDeg[0] + (slot.rollDeg[1] - slot.rollDeg[0]) * Unit(Mix(slotKey ^ 5u));
        out.rollRad = roll * kDegToRad;
        out.sizeM = stamp.sizeM;
        out.depthM = stamp.depthM;
        // Explicit state keys keep their original opacity without a story channel.
        if (scorch && story.burn != 0) {
            out.weight = story.burn / 255.f;
        } else if (!scorch && (damage || repair) && story.damage != 0) {
            out.weight = story.FractureWeight();
        }
        placed.push_back(out);
    }
    std::stable_sort(placed.begin(), placed.end(), [&](const PlacedStamp& a, const PlacedStamp& b) {
        if (a.layer != b.layer)
            return a.layer < b.layer;
        const auto& left = stamps[a.stampIndex].id;
        const auto& right = stamps[b.stampIndex].id;
        if (left != right)
            return left < right;
        return a.slotIndex < b.slotIndex;
    });
    return placed;
}

std::string_view DecalQualityName(DecalQuality value) {
    switch (value) {
        case DecalQuality::Off:
            return "off";
        case DecalQuality::Low:
            return "low";
        case DecalQuality::Medium:
            return "medium";
        case DecalQuality::High:
            return "high";
    }
    return "";
}

bool ParseDecalQuality(std::string_view name, DecalQuality& value) {
    for (const auto candidate :
         {DecalQuality::Off, DecalQuality::Low, DecalQuality::Medium, DecalQuality::High}) {
        if (name == DecalQualityName(candidate)) {
            value = candidate;
            return true;
        }
    }
    return false;
}

DecalBudget BudgetFor(DecalQuality quality) {
    switch (quality) {
        case DecalQuality::Off:
            return {0, 0.0f};
        case DecalQuality::Low:
            return {32, 24.0f};
        case DecalQuality::Medium:
            return {96, 48.0f};
        case DecalQuality::High:
            return {256, 96.0f};
    }
    return {0, 0.0f};
}

DecalSelection SelectDecals(std::span<const DecalCandidate> candidates,
                            const StampVec3& eye,
                            const DecalBudget& budget,
                            std::span<const DecalFrustumPlane> frustum) {
    DecalSelection result;
    struct Kept {
        std::uint32_t index;
        float distanceSquared;
    };
    std::vector<Kept> kept;
    kept.reserve(candidates.size());
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const DecalCandidate& c = candidates[i];
        const float dx = c.center[0] - eye[0];
        const float dy = c.center[1] - eye[1];
        const float dz = c.center[2] - eye[2];
        const float distanceSquared = dx * dx + dy * dy + dz * dz;
        const float reach = budget.maxDistanceM + c.radius;
        if (budget.maxDecals == 0 || !(distanceSquared <= reach * reach)) {
            ++result.culledByDistance;
            continue;
        }
        const bool outside = std::any_of(frustum.begin(), frustum.end(), [&](const auto& plane) {
            return plane[0] * c.center[0] + plane[1] * c.center[1] + plane[2] * c.center[2] +
                       plane[3] <
                   -c.radius;
        });
        if (outside) {
            ++result.culledByFrustum;
            continue;
        }
        kept.push_back({static_cast<std::uint32_t>(i), distanceSquared});
    }
    if (kept.size() > budget.maxDecals) {
        std::sort(kept.begin(), kept.end(), [&](const Kept& a, const Kept& b) {
            if (a.distanceSquared != b.distanceSquared)
                return a.distanceSquared < b.distanceSquared;
            return candidates[a.index].id < candidates[b.index].id;
        });
        result.culledByCap = static_cast<std::uint32_t>(kept.size() - budget.maxDecals);
        kept.resize(budget.maxDecals);
    }
    result.indices.reserve(kept.size());
    for (const auto& k : kept)
        result.indices.push_back(k.index);
    std::sort(result.indices.begin(), result.indices.end());
    return result;
}

namespace {
// The atlas bake is integer-only so its bytes are identical on every compiler and platform.
// Coordinates are fixed point with 1024 units across a cell, centred on zero.
constexpr std::int32_t kUnit = 1024;

std::uint32_t Hash2(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    std::uint32_t h = static_cast<std::uint32_t>(x) * 0x27d4eb2du ^
                      static_cast<std::uint32_t>(y) * 0x165667b1u ^ seed * 0x9e3779b1u;
    h ^= h >> 15;
    h *= 0x85ebca77u;
    h ^= h >> 13;
    h *= 0xc2b2ae3du;
    h ^= h >> 16;
    return h;
}

std::int32_t ISqrt(std::int64_t value) {
    if (value <= 0)
        return 0;
    std::int64_t root = static_cast<std::int64_t>(std::sqrt(static_cast<double>(value)));
    while (root * root > value)
        --root;
    while ((root + 1) * (root + 1) <= value)
        ++root;
    return static_cast<std::int32_t>(root);
}

std::int32_t Clamp(std::int32_t v, std::int32_t lo, std::int32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Soft coverage 0..255 from a signed distance (positive inside) with a fixed feather.
std::int32_t Coverage(std::int32_t inside) {
    constexpr std::int32_t kFeather = 28;
    return Clamp(inside * 255 / kFeather, 0, 255);
}

// Value noise 0..255 with `cells` lattice cells across the stamp.
std::int32_t ValueNoise(std::int32_t x, std::int32_t y, std::int32_t cells, std::uint32_t seed) {
    const std::int32_t u = (x + kUnit / 2) * cells;
    const std::int32_t v = (y + kUnit / 2) * cells;
    const std::int32_t ix = u >= 0 ? u / kUnit : -((-u + kUnit - 1) / kUnit);
    const std::int32_t iy = v >= 0 ? v / kUnit : -((-v + kUnit - 1) / kUnit);
    std::int32_t fx = u - ix * kUnit;
    std::int32_t fy = v - iy * kUnit;
    // Smoothstep in fixed point.
    fx = fx * fx / kUnit * (3 * kUnit - 2 * fx) / kUnit;
    fy = fy * fy / kUnit * (3 * kUnit - 2 * fy) / kUnit;
    const auto corner = [&](std::int32_t cx, std::int32_t cy) {
        return static_cast<std::int32_t>(Hash2(cx, cy, seed) & 255u);
    };
    const std::int32_t a = corner(ix, iy) * (kUnit - fx) + corner(ix + 1, iy) * fx;
    const std::int32_t b = corner(ix, iy + 1) * (kUnit - fx) + corner(ix + 1, iy + 1) * fx;
    return (a / kUnit * (kUnit - fy) + b / kUnit * fy) / kUnit;
}

struct Texel {
    std::int32_t gray = 128;
    std::int32_t alpha = 0;
};

std::int32_t
DiscCoverage(std::int32_t x, std::int32_t y, std::int32_t cx, std::int32_t cy, std::int32_t r) {
    return Coverage(r - ISqrt(static_cast<std::int64_t>(x - cx) * (x - cx) +
                              static_cast<std::int64_t>(y - cy) * (y - cy)));
}

Texel MakerMark(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    const std::int32_t r =
        ISqrt(static_cast<std::int64_t>(x) * x + static_cast<std::int64_t>(y) * y);
    const std::int32_t ring = Coverage(52 - std::abs(r - 330));
    const std::int32_t bar = Coverage(std::min(46 - std::abs(x), 230 - std::abs(y)));
    const std::int32_t wing =
        Coverage(std::min(40 - std::abs(std::abs(y) - 90), 200 - std::abs(x)));
    Texel t;
    t.alpha = std::max({ring, bar, wing});
    t.gray = 70 + ValueNoise(x, y, 8, seed) / 5;
    return t;
}

Texel Glyph(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    const std::int32_t r =
        ISqrt(static_cast<std::int64_t>(x) * x + static_cast<std::int64_t>(y) * y);
    const std::int32_t circle = Coverage(40 - std::abs(r - 360));
    // Three descending bars and a hanging dot, an abstract trade glyph.
    std::int32_t bars = 0;
    for (std::int32_t i = -1; i <= 1; ++i)
        bars = std::max(
            bars, Coverage(std::min(34 - std::abs(y - i * 130), 250 - i * i * 70 - std::abs(x))));
    const std::int32_t dot = DiscCoverage(x, y, 0, 270, 58);
    Texel t;
    t.alpha = std::max({circle, bars, dot});
    t.gray = 60 + ValueNoise(x, y, 6, seed) / 6;
    return t;
}

Texel Crack(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    // Cellular edges: the gap between the nearest and second nearest feature point is small on a
    // crack line.
    constexpr std::int32_t kCells = 3;
    constexpr std::int32_t kCell = kUnit / kCells;
    const std::int32_t gx = (x + kUnit / 2) / kCell;
    const std::int32_t gy = (y + kUnit / 2) / kCell;
    std::int32_t best = 1 << 30;
    std::int32_t second = 1 << 30;
    for (std::int32_t oy = -1; oy <= 1; ++oy) {
        for (std::int32_t ox = -1; ox <= 1; ++ox) {
            const std::int32_t cx = gx + ox;
            const std::int32_t cy = gy + oy;
            const std::uint32_t h = Hash2(cx, cy, seed);
            const std::int32_t px =
                cx * kCell + static_cast<std::int32_t>(h & 255u) * kCell / 256 - kUnit / 2;
            const std::int32_t py =
                cy * kCell + static_cast<std::int32_t>((h >> 8) & 255u) * kCell / 256 - kUnit / 2;
            const std::int32_t d = ISqrt(static_cast<std::int64_t>(x - px) * (x - px) +
                                         static_cast<std::int64_t>(y - py) * (y - py));
            if (d < best) {
                second = best;
                best = d;
            } else if (d < second) {
                second = d;
            }
        }
    }
    const std::int32_t line = Coverage(30 - (second - best) / 2);
    const std::int32_t r =
        ISqrt(static_cast<std::int64_t>(x) * x + static_cast<std::int64_t>(y) * y);
    const std::int32_t mask = Coverage((460 - r) / 3);
    // Break the lines into segments so the stamp reads as a crack, not a web.
    const std::int32_t segment = ValueNoise(x, y, 5, seed ^ 0x5bd1e995u) > 96 ? 255 : 0;
    Texel t;
    t.alpha = line * mask / 255 * segment / 255;
    t.gray = 22 + ValueNoise(x, y, 12, seed) / 12;
    return t;
}

Texel Repair(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    const std::int32_t edge = std::min(380 - std::abs(x), 300 - std::abs(y));
    const std::int32_t patch = Coverage(edge);
    // Stitches run along the border every 96 units.
    const std::int32_t along = std::abs(x) > std::abs(y) * 380 / 300 ? y : x;
    const std::int32_t cell = ((along % 96) + 96) % 96;
    const bool stitch = edge >= 40 && edge <= 90 && cell > 30 && cell < 66;
    Texel t;
    t.alpha = patch;
    t.gray = (stitch ? 40 : 190) + ValueNoise(x, y, 14, seed) / 10;
    return t;
}

Texel Scorch(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    const std::int32_t r =
        ISqrt(static_cast<std::int64_t>(x) * x + static_cast<std::int64_t>(y) * y);
    const std::int32_t fall = Clamp((470 - r) * 255 / 470, 0, 255);
    const std::int32_t smooth = fall * fall / 255;
    const std::int32_t grain = 150 + ValueNoise(x, y, 6, seed) * 105 / 255;
    Texel t;
    t.alpha = smooth * grain / 255;
    t.gray = 18 + ValueNoise(x, y, 16, seed ^ 0x2545f491u) / 14;
    return t;
}

Texel Splatter(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    std::int32_t coverage =
        DiscCoverage(x, y, 0, 0, 150 + static_cast<std::int32_t>(Hash2(0, 0, seed) & 31u));
    for (std::int32_t i = 0; i < 9; ++i) {
        const std::uint32_t h = Hash2(i, 7, seed);
        const std::int32_t angle = static_cast<std::int32_t>(h & 255u);
        // Eight-direction lookup keeps the droplets integer-only.
        constexpr std::int32_t kDirX[8] = {1024, 724, 0, -724, -1024, -724, 0, 724};
        constexpr std::int32_t kDirY[8] = {0, 724, 1024, 724, 0, -724, -1024, -724};
        const std::int32_t dist = 190 + static_cast<std::int32_t>((h >> 8) & 255u);
        const std::int32_t cx = kDirX[angle & 7] * dist / kUnit;
        const std::int32_t cy = kDirY[angle & 7] * dist / kUnit;
        const std::int32_t radius = 24 + static_cast<std::int32_t>((h >> 16) & 63u);
        coverage = std::max(coverage, DiscCoverage(x, y, cx, cy, radius));
    }
    Texel t;
    t.alpha = coverage;
    t.gray = 110 + ValueNoise(x, y, 10, seed) / 8;
    return t;
}

std::int32_t
EllipseCoverage(std::int32_t x, std::int32_t y, std::int32_t cy, std::int32_t rx, std::int32_t ry) {
    const std::int64_t u = static_cast<std::int64_t>(x) * kUnit / rx;
    const std::int64_t v = static_cast<std::int64_t>(y - cy) * kUnit / ry;
    return Coverage((kUnit - ISqrt(u * u + v * v)) * std::min(rx, ry) / kUnit);
}

// Both prints point along +Y, the way the walker was going.
Texel Bootprint(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    const std::int32_t sole = EllipseCoverage(x, y, 150, 170, 290);
    const std::int32_t heel = EllipseCoverage(x, y, -320, 135, 140);
    const bool tread = ((y % 110) + 110) % 110 < 36;
    Texel t;
    t.alpha = std::max(sole, heel) * (200 + ValueNoise(x, y, 8, seed) * 55 / 255) / 255;
    t.gray = (tread ? 120 : 70) + ValueNoise(x, y, 14, seed) / 8;
    return t;
}

Texel Pawprint(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    std::int32_t coverage = EllipseCoverage(x, y, -130, 210, 170);
    constexpr std::int32_t kToes[4][2] = {{-270, 90}, {-105, 240}, {105, 240}, {270, 90}};
    for (const auto& toe : kToes)
        coverage = std::max(coverage, DiscCoverage(x, y, toe[0], toe[1], 92));
    Texel t;
    t.alpha = coverage * (200 + ValueNoise(x, y, 8, seed) * 55 / 255) / 255;
    t.gray = 70 + ValueNoise(x, y, 12, seed) / 8;
    return t;
}

Texel Generate(StampKind kind, std::int32_t x, std::int32_t y, std::uint32_t seed) {
    switch (kind) {
        case StampKind::MakerMark:
            return MakerMark(x, y, seed);
        case StampKind::Glyph:
            return Glyph(x, y, seed);
        case StampKind::Crack:
            return Crack(x, y, seed);
        case StampKind::Repair:
            return Repair(x, y, seed);
        case StampKind::Scorch:
            return Scorch(x, y, seed);
        case StampKind::Splatter:
            return Splatter(x, y, seed);
        case StampKind::Bootprint:
            return Bootprint(x, y, seed);
        case StampKind::Pawprint:
            return Pawprint(x, y, seed);
        case StampKind::Count:
            break;
    }
    return {};
}
} // namespace

DecalAtlasImage BakeProceduralAtlas(const DecalManifest& manifest) {
    const auto& spec = manifest.Atlas();
    DecalAtlasImage image;
    image.width = spec.columns * spec.cellPx;
    image.height = image.width;
    image.rgba.assign(static_cast<std::size_t>(image.width) * image.height * 4u, 0u);
    const auto stamps = manifest.Stamps();
    for (std::size_t index = 0; index < stamps.size(); ++index) {
        const DecalStamp& stamp = stamps[index];
        const std::uint32_t originX = (stamp.cell % spec.columns) * spec.cellPx;
        const std::uint32_t originY = (stamp.cell / spec.columns) * spec.cellPx;
        // The seed is the stamp id, so reordering the manifest keeps each stamp's pixels.
        const auto seed = static_cast<std::uint32_t>(Fnv1a(stamp.id));
        const auto side = static_cast<std::int32_t>(spec.cellPx);
        for (std::int32_t py = 0; py < side; ++py) {
            for (std::int32_t px = 0; px < side; ++px) {
                // Texel centre, normalised to [-512, 512) with +Y up the cell.
                const std::int32_t x = ((2 * px + 1) * kUnit) / (2 * side) - kUnit / 2;
                const std::int32_t y = ((2 * py + 1) * kUnit) / (2 * side) - kUnit / 2;
                const Texel t = Generate(stamp.kind, x, y, seed);
                const auto gray = static_cast<std::uint8_t>(Clamp(t.gray, 0, 255));
                const std::size_t at =
                    (static_cast<std::size_t>(originY + static_cast<std::uint32_t>(py)) *
                         image.width +
                     originX + static_cast<std::uint32_t>(px)) *
                    4u;
                image.rgba[at + 0] = gray;
                image.rgba[at + 1] = gray;
                image.rgba[at + 2] = gray;
                image.rgba[at + 3] = static_cast<std::uint8_t>(Clamp(t.alpha, 0, 255));
            }
        }
    }
    return image;
}

std::array<float, 4> AtlasRect(const DecalManifest& manifest, const DecalStamp& stamp) {
    const auto& spec = manifest.Atlas();
    const float step = 1.0f / static_cast<float>(spec.columns);
    const float u0 = static_cast<float>(stamp.cell % spec.columns) * step;
    const float v0 = static_cast<float>(stamp.cell / spec.columns) * step;
    return {u0, v0, u0 + step, v0 + step};
}

} // namespace Luminumbra::Materials
