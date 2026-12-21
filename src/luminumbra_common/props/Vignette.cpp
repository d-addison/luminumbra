#include "Vignette.h"

#include "../authoring/KitJson.h"
#include "../core/DeterministicMath.h"
#include "../world/GroundObjectStore.h"

#include <algorithm>
#include <bit>
#include <map>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Props {
namespace {
namespace Kit = Authoring::KitJson;
using Kit::Json;
using Kit::Number;
using Kit::Require;
using Rng = luminumbra::core::DeterministicRng;

std::vector<std::string> Names(const Json& list) {
    Require(list.is_array() && list.size() <= 64, "expected at most 64 names");
    std::vector<std::string> result;
    for (const auto& entry : list) {
        const auto name = entry.get<std::string>();
        Require(Kit::Identifier(name) && std::ranges::find(result, name) == result.end(),
                "invalid or duplicate vignette tag");
        result.push_back(name);
    }
    return result;
}

std::uint32_t Count(const Json& value, std::uint32_t limit) {
    Require(value.is_number_unsigned() && value.get<Id>() <= limit, "invalid vignette count");
    return value.get<std::uint32_t>();
}

std::array<double, 5> Story(const Json& fields) {
    constexpr std::array keys{"age", "neglect", "burn", "flood_line", "damage"};
    Kit::FieldsOptional(fields, {}, {"age", "neglect", "burn", "flood_line", "damage"});
    std::array<double, 5> result{};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (fields.contains(keys[i])) {
            result[i] = Number(fields.at(keys[i]), 0, 1, keys[i]);
        }
    }
    return result;
}

Authoring::VariationSet Filter(const Authoring::VariationSets& sets,
                               const Json& row,
                               const std::set<std::string>& cultures) {
    Require(row.at("pool").is_string() && !row.at("pool").get_ref<const std::string&>().empty(),
            "vignette slot needs a nonempty variation pool binding");
    const auto name = Kit::Id(row, "pool");
    const auto found = sets.vignetteSlots.find(name);
    Require(found != sets.vignetteSlots.end() && found->second,
            "unknown vignette slot pool " + name);
    auto filters = row.value("part_cultures", Json::object());
    Require(filters.is_object(), "expected per-part culture tags");
    Authoring::VariationSet choices;
    for (const auto& part : found->second->pool) {
        if (filters.contains(part.part)) {
            const auto tags = Names(filters.at(part.part));
            filters.erase(part.part);
            if (!tags.empty() && std::ranges::none_of(tags, [&](const auto& tag) {
                    return cultures.contains(tag);
                })) {
                continue;
            }
        }
        if (part.weight > 0) {
            choices.totalWeight += part.weight;
            choices.pool.push_back({part.part, part.weight, choices.totalWeight});
        }
    }
    Require(filters.empty(), "culture filter names a part outside pool " + name);
    Require(choices.pool.size() >= 2,
            "vignette slot pool " + name + " needs at least two selectable parts");
    double previous = 0;
    for (auto& part : choices.pool) {
        part.upperBound /= choices.totalWeight;
        Require(part.upperBound > previous, "unselectable vignette weight in " + name);
        previous = part.upperBound;
    }
    return choices;
}

Id Nonzero(Id value) {
    return value == 0 ? 1 : value;
}

Id SiteKey(const VignetteSite& site, Id baseline, std::uint32_t copy) {
    Require(site.revision != 0, "missing vignette rule revision");
    const Id cell = (static_cast<Id>(static_cast<std::uint32_t>(site.cellX)) << 32) |
                    static_cast<std::uint32_t>(site.cellZ);
    const Id candidate = (static_cast<Id>(site.ordinal) << 32) | copy;
    const auto siteSeed = Rng::seeded(site.seed, site.revision, cell).next_u64();
    return Nonzero(Rng::seeded(siteSeed, baseline, candidate).next_u64());
}

std::int64_t Millimetres(double meters) {
    const double scaled = meters * 1000;
    return static_cast<std::int64_t>(scaled + (scaled < 0 ? -0.5 : 0.5));
}

Components InitialValues(const Components& defaults, const VignettePiece& piece) {
    Components result = defaults;
    Row motion(16);
    for (std::size_t i = 0; i < piece.position.size(); ++i) {
        motion[i] = std::bit_cast<Id>(piece.position[i]);
    }
    for (std::size_t i = 0; i < piece.rotation.size(); ++i) {
        motion[i + 6] = std::bit_cast<std::uint32_t>(piece.rotation[i]);
    }
    result[Tag::Motion][0] = std::move(motion);
    Id packed = 0;
    for (std::size_t i = 0; i < piece.story.size(); ++i) {
        packed |= static_cast<Id>(piece.story[i]) << (8 * i);
    }
    result[Tag::Story] = {{0, {packed}}};
    return result;
}

void ReadValues(VignettePiece& piece, const Record& record) {
    piece.persistentId = record.id;
    piece.part = record.creation.part;
    const auto& motion = record.components.at(Tag::Motion).at(0);
    for (std::size_t i = 0; i < piece.position.size(); ++i) {
        piece.position[i] = std::bit_cast<std::int64_t>(motion.at(i));
    }
    for (std::size_t i = 0; i < piece.rotation.size(); ++i) {
        const auto bits = static_cast<std::uint32_t>(motion.at(i + 6));
        piece.rotation[i] = std::bit_cast<float>(bits);
    }
    const Id packed = record.components.at(Tag::Story).at(0).at(0);
    for (std::size_t i = 0; i < piece.story.size(); ++i) {
        piece.story[i] = static_cast<std::uint8_t>(packed >> (8 * i));
    }
}

std::map<Id, const Record*> Existing(const State& state, const VignetteSite& site) {
    std::map<Id, const Record*> result;
    const Region origin{site.cellX, site.cellZ};
    for (const auto& record : state.roots) {
        const auto& creation = record.creation;
        if (creation.source == Source::Generated && creation.origin_cell == origin) {
            result.emplace(creation.site, &record);
        }
    }
    return result;
}
} // namespace

Vignette Vignette::Load(std::string_view sidecar,
                        const Authoring::VariationSets& sets,
                        const std::set<std::string>& cultures) try {
    const auto data = Kit::Parse(sidecar);
    Kit::FieldsOptional(data, {"schema", "kit_id", "id", "slots"}, {"row_step"});
    Require(data.at("schema") == "luminumbra.vignette.v1", "unsupported vignette schema");
    Vignette result;
    const auto id = Kit::Id(data, "id");
    result.m_kit = Kit::Id(data, "kit_id");
    Require(result.m_kit == sets.kitId, "vignette kit_id mismatch");
    const auto domain = Rng::for_module(0, result.m_kit, id, 0, 0).next_u64();
    if (data.contains("row_step")) {
        result.m_rowStep = Count(data.at("row_step"), 65535);
        Require(result.m_rowStep != 0, "zero vignette row step");
    }
    const auto& rows = data.at("slots");
    Require(rows.is_array() && !rows.empty() && rows.size() <= 64,
            "vignette needs a nonempty slot pool of at most 64 slots");
    std::set<std::string> seen;
    std::uint32_t capacity = 0;
    for (const auto& row : rows) {
        Kit::FieldsOptional(row,
                            {"id", "pool", "class", "position", "support"},
                            {"part_cultures",
                             "count",
                             "probability",
                             "position_jitter",
                             "yaw",
                             "yaw_jitter",
                             "story",
                             "story_jitter",
                             "trace_stamps",
                             "loot_hook",
                             "cycle_stride"});
        Slot slot;
        slot.id = Kit::Id(row, "id");
        Require(seen.insert(slot.id).second, "duplicate vignette slot " + slot.id);
        slot.baseline = Nonzero(Rng::for_module(domain, "vignette", slot.id, 0, 0).next_u64());
        slot.choices = Filter(sets, row, cultures);
        slot.authority = row.at("class") == "authority";
        Require(slot.authority || row.at("class") == "cosmetic", "unknown vignette slot class");
        if (row.contains("loot_hook")) {
            Require(slot.authority, "loot hooks require an authority slot");
            slot.loot = Kit::Id(row, "loot_hook");
            Require(sets.loot.contains(slot.loot), "unknown loot hook " + slot.loot);
        }
        const auto& support = row.at("support");
        Require(support == "ground" || support == "socket" || support == "surface",
                "invalid vignette support");
        slot.support = support == "socket"    ? SupportRule::Socket
                       : support == "surface" ? SupportRule::Surface
                                              : SupportRule::Ground;
        Require(row.contains("probability") != row.contains("count"),
                "specify exactly one of count and probability");
        if (row.contains("count")) {
            const auto& range = row.at("count");
            Require(range.is_array() && range.size() == 2, "expected vignette count range");
            slot.minimum = Count(range.front(), 64);
            slot.maximum = Count(range.back(), 64);
            Require(slot.minimum <= slot.maximum && slot.maximum > 0, "invalid slot count range");
        } else {
            slot.probability = Number(row.at("probability"), 0, 1, "probability");
        }
        capacity += slot.maximum;
        Require(capacity <= 64, "vignette exceeds 64 pieces");
        if (row.contains("cycle_stride")) {
            slot.stride = Count(row.at("cycle_stride"), 65535);
            const auto& pool = slot.choices.pool;
            const auto weight = pool.front().weight;
            const auto uniform = std::ranges::all_of(
                pool, [weight](const auto& member) { return member.weight == weight; });
            Require(slot.stride != 0 && uniform,
                    "cycle_stride requires a positive stride and equal weights");
        }
        slot.position = Kit::Vec3(row.at("position"), -100, 100, "position");
        if (row.contains("position_jitter")) {
            slot.jitter = Kit::Vec3(row.at("position_jitter"), 0, 100, "position_jitter");
        }
        slot.yaw = Number(row.value("yaw", Json(0)), -180, 180, "yaw");
        slot.yawJitter = Number(row.value("yaw_jitter", Json(0)), 0, 180, "yaw_jitter");
        slot.story = Story(row.value("story", Json::object()));
        slot.storyJitter = Story(row.value("story_jitter", Json::object()));
        slot.stamps = Names(row.value("trace_stamps", Json::array()));
        result.m_slots.push_back(std::move(slot));
    }
    std::ranges::sort(result.m_slots, {}, &Slot::id);
    return result;
} catch (const Json::exception&) {
    throw std::invalid_argument("invalid vignette JSON");
}

// A mixed-radix digit of the same spatial sequence for each equal-weight pool. The signed
// modulo is Euclidean across the origin. Per-slot rotations preserve every combination.
std::size_t
Vignette::cycleIndex(const Slot& slot, const VignetteSite& site, std::uint32_t copy) const {
    const auto size = slot.choices.pool.size();
    const auto cell =
        static_cast<std::int64_t>(site.cellX) + static_cast<std::int64_t>(m_rowStep) * site.cellZ;
    const auto period = static_cast<std::int64_t>(size) * slot.stride;
    const auto residue = (cell % period + period) % period;
    const auto offset = Rng::seeded(site.seed, site.revision, site.ordinal).next_u64();
    const auto digit = (static_cast<Id>(residue) + offset % static_cast<Id>(period)) / slot.stride;
    return static_cast<std::size_t>((digit + Rng::mix(slot.baseline ^ copy) % size) % size);
}

std::uint32_t Vignette::count(const Slot& slot, const VignetteSite& site) const {
    Rng rng(SiteKey(site, slot.baseline, UINT32_MAX));
    const double draw = static_cast<double>(rng.next_u64() >> 11) * 0x1p-53;
    if (draw >= slot.probability) {
        return 0;
    }
    const auto width = slot.maximum - slot.minimum + 1;
    return slot.minimum + static_cast<std::uint32_t>(rng.next_u64() % width);
}

std::optional<VignettePiece> Vignette::sample(const Slot& slot,
                                              const VignetteSite& site,
                                              std::uint32_t copy,
                                              const SupportQuery& support) const {
    const Id key = SiteKey(site, slot.baseline, copy);
    Rng rng(Rng::mix(key));
    const auto jitter = [&rng](double radius) {
        return (2.0 * static_cast<double>(rng.next_unit()) - 1.0) * radius;
    };
    PositionMm anchor{32'000LL * site.cellX + 16'000, 0, 32'000LL * site.cellZ + 16'000};
    PositionMm offset{};
    for (std::size_t i = 0; i < anchor.size(); ++i) {
        anchor[i] += Millimetres(slot.position[i]);
        offset[i] = Millimetres(jitter(slot.jitter[i]));
        if (slot.support != SupportRule::Socket && i != 1) {
            anchor[i] += offset[i];
            offset[i] = 0;
        }
    }
    const auto resolved = support(slot.support, slot.id, anchor);
    if (!resolved.has_value()) {
        return std::nullopt;
    }
    VignettePiece piece;
    piece.position = *resolved;
    for (std::size_t i = 0; i < anchor.size(); ++i) {
        const auto limit = i == 1 ? world::GroundObjectStore::kMaxVerticalMm
                                  : world::GroundObjectStore::kMaxCoordinateMm;
        Require(piece.position[i] > -limit - offset[i] && piece.position[i] < limit - offset[i],
                "vignette support outside world bounds");
        piece.position[i] += offset[i];
    }
    piece.slot = slot.id;
    const auto& choices = slot.choices;
    const auto index = slot.stride == 0 ? choices.selectIndex(key) : cycleIndex(slot, site, copy);
    piece.part = choices.pool.at(index).part;
    const float half =
        static_cast<float>(slot.yaw + jitter(slot.yawJitter)) * (DeterministicMath::kPi / 360.0f);
    const float y = DeterministicMath::Sin(half);
    const float w = DeterministicMath::Cos(half);
    const float length = DeterministicMath::Sqrt(y * y + w * w);
    piece.rotation = {0, y / length, 0, w / length};
    for (std::size_t i = 0; i < piece.story.size(); ++i) {
        const auto value = std::clamp(slot.story[i] + jitter(slot.storyJitter[i]), 0.0, 1.0);
        piece.story[i] = static_cast<std::uint8_t>(value * 255 + 0.5);
    }
    piece.traceStamps = slot.stamps;
    piece.lootHook = slot.loot;
    return piece;
}

std::vector<VignettePiece> Vignette::cosmetics(const VignetteSite& site,
                                               const SupportQuery& support) const {
    std::vector<VignettePiece> result;
    for (const auto& slot : m_slots) {
        if (!slot.authority) {
            const auto copies = count(slot, site);
            for (std::uint32_t i = 0; i < copies; ++i) {
                auto piece = sample(slot, site, i, support);
                if (piece.has_value()) {
                    result.push_back(std::move(*piece));
                }
            }
        }
    }
    return result;
}

std::string Vignette::place(State& server,
                            const Defaults& defaults,
                            const VignetteSite& site,
                            const SupportQuery& support) const {
    const auto existing = Existing(server, site);
    Delta delta;
    delta.identity = server.identity;
    delta.base = server.sequence;
    delta.sequence = server.sequence + 1;
    delta.tick = server.tick;
    delta.allocator = server.allocator;
    for (const auto& slot : m_slots) {
        if (!slot.authority) {
            continue;
        }
        const auto copies = count(slot, site);
        for (std::uint32_t i = 0; i < copies; ++i) {
            const Id key = SiteKey(site, slot.baseline, i);
            // Includes removed and consumed roots. Never query support again for those sites.
            if (const auto prior = existing.find(key); prior != existing.end()) {
                const auto& creation = prior->second->creation;
                Require(creation.kit == m_kit && creation.baseline_id == slot.baseline &&
                            creation.authority_revision == site.revision,
                        "vignette site collision");
                continue;
            }
            const auto piece = sample(slot, site, i, support);
            if (!piece.has_value()) {
                continue;
            }
            Require((server.identity.capabilities & kStoryCapability) != 0,
                    "vignette authority requires story capability");
            const auto base = defaults.parts.find({m_kit, piece->part});
            Require(base != defaults.parts.end(), "missing prop defaults for " + piece->part);
            Record root;
            root.id = root.group = delta.allocator++;
            root.revision = root.generation = 1;
            world::GroundObject location;
            location.x_mm = piece->position[0];
            location.z_mm = piece->position[2];
            const auto owner = world::GroundObjectStore::region_of(location);
            root.owner = {owner.x, owner.z};
            root.creation = {m_kit,
                             piece->part,
                             Source::Generated,
                             {site.cellX, site.cellZ},
                             key,
                             slot.baseline,
                             site.revision,
                             server.tick,
                             0};
            root.components = InitialValues(base->second, *piece);
            Change change;
            change.operation = Operation::Create;
            change.id = root.id;
            change.revision = change.generation = 1;
            change.feedback = 1;
            change.creation = std::move(root);
            delta.changes.push_back(std::move(change));
        }
    }
    if (delta.changes.empty()) {
        return {};
    }
    auto wire = EncodeDelta(delta);
    Require(Apply(server, wire, defaults), "vignette placement refused by prop state");
    return wire;
}

std::vector<VignettePiece> Vignette::authority(const State& state, const VignetteSite& site) const {
    const auto existing = Existing(state, site);
    std::vector<VignettePiece> result;
    for (const auto& slot : m_slots) {
        if (!slot.authority) {
            continue;
        }
        for (std::uint32_t i = 0; i < slot.maximum; ++i) {
            const auto found = existing.find(SiteKey(site, slot.baseline, i));
            if (found == existing.end() || found->second->decision != Decision::Accepted) {
                continue;
            }
            const auto& root = *found->second;
            Require(root.creation.kit == m_kit && root.creation.baseline_id == slot.baseline &&
                        root.creation.authority_revision == site.revision,
                    "vignette site mismatch");
            auto& piece = result.emplace_back();
            piece.slot = slot.id;
            piece.traceStamps = slot.stamps;
            piece.lootHook = slot.loot;
            ReadValues(piece, root);
        }
    }
    return result;
}

} // namespace Luminumbra::Props
