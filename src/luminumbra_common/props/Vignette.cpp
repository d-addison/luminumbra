#include "Vignette.h"

#include "../authoring/KitJson.h"
#include "../core/DeterministicMath.h"
#include "../world/GroundObjectStore.h"

#include <algorithm>
#include <bit>
#include <cmath>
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

constexpr std::size_t kMaxStorylineLength = 64;
constexpr std::size_t kMaxSplinePoints = 4096;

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

std::array<double, 5> StoryChannels(const Json& fields, std::array<bool, 5>& present) {
    constexpr std::array keys{"age", "neglect", "burn", "flood_line", "damage"};
    Kit::FieldsOptional(fields, {}, {"age", "neglect", "burn", "flood_line", "damage"});
    std::array<double, 5> result{};
    present = {};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (fields.contains(keys[i])) {
            result[i] = Number(fields.at(keys[i]), 0, 1, keys[i]);
            present[i] = true;
        }
    }
    return result;
}

std::array<double, 5> Story(const Json& fields) {
    std::array<bool, 5> unused{};
    return StoryChannels(fields, unused);
}

StorylineLink ParseStoryline(const Json& fields, std::string_view vignetteId) {
    Kit::FieldsOptional(fields,
                        {"story_seed", "order"},
                        {"previous", "next", "trace_stamps", "story", "story_jitter"});
    StorylineLink link;
    link.storySeed = Kit::Id(fields, "story_seed");
    link.order = Count(fields.at("order"), static_cast<std::uint32_t>(kMaxStorylineLength - 1));
    if (fields.contains("previous")) {
        auto previous = Kit::Id(fields, "previous");
        Require(link.order > 0, "first storyline vignette cannot declare a previous link");
        Require(previous != vignetteId, "storyline previous link cannot reference itself");
        link.previous = std::move(previous);
    }
    if (fields.contains("next")) {
        auto nextId = Kit::Id(fields, "next");
        Require(nextId != vignetteId, "storyline next link cannot reference itself");
        if (link.previous) {
            Require(nextId != *link.previous, "storyline previous and next links must differ");
        }
        link.next = std::move(nextId);
    }
    if (fields.contains("trace_stamps")) {
        link.traceStamps = Names(fields.at("trace_stamps"));
    }
    if (fields.contains("story")) {
        link.story = StoryChannels(fields.at("story"), link.hasStory);
    }
    if (fields.contains("story_jitter")) {
        link.storyJitter = StoryChannels(fields.at("story_jitter"), link.hasStoryJitter);
    }
    return link;
}

std::int32_t FloorCell(std::int64_t coordinateMm) {
    constexpr std::int64_t kCellMm = 32'000;
    const std::int64_t quotient = coordinateMm / kCellMm;
    const std::int64_t remainder = coordinateMm % kCellMm;
    return static_cast<std::int32_t>(remainder < 0 ? quotient - 1 : quotient);
}

void CheckPositionBounds(const PositionMm& position, const PositionMm& offset) {
    for (std::size_t i = 0; i < position.size(); ++i) {
        const auto limit = i == 1 ? world::GroundObjectStore::kMaxVerticalMm
                                  : world::GroundObjectStore::kMaxCoordinateMm;
        Require(position[i] > -limit - offset[i] && position[i] < limit - offset[i],
                "vignette support outside world bounds");
    }
}

struct SplineSample {
    double x{};
    double z{};
    std::array<float, 2> direction{};
};

struct SplineTable {
    std::vector<glm::dvec2> points;
    std::vector<double> arcLengths;
};

SplineTable BuildSplineTable(std::span<const glm::dvec2> spline) {
    Require(spline.size() >= 2 && spline.size() <= kMaxSplinePoints,
            "storyline attract spline requires between 2 and 4096 points");
    const double maxCoordM =
        static_cast<double>(world::GroundObjectStore::kMaxCoordinateMm) / 1000.0 - 200.0;
    SplineTable table;
    table.points.assign(spline.begin(), spline.end());
    table.arcLengths.reserve(spline.size());
    table.arcLengths.push_back(0.0);
    for (std::size_t i = 0; i < spline.size(); ++i) {
        const auto& pt = spline[i];
        Require(std::isfinite(pt.x) && std::isfinite(pt.y) && std::abs(pt.x) < maxCoordM &&
                    std::abs(pt.y) < maxCoordM,
                "storyline attract spline point out of bounds");
        if (i > 0) {
            const double dx = pt.x - spline[i - 1].x;
            const double dz = pt.y - spline[i - 1].y;
            const double segLength = std::hypot(dx, dz);
            Require(std::isfinite(segLength) && segLength > 0.0,
                    "degenerate storyline attract spline segment");
            const double total = table.arcLengths.back() + segLength;
            Require(std::isfinite(total), "storyline attract spline length overflow");
            table.arcLengths.push_back(total);
        }
    }
    Require(table.arcLengths.back() > 0.0, "zero-length storyline attract spline");
    return table;
}

SplineSample SampleSplineAt(const SplineTable& table, double arcLengthM) {
    const auto it = std::lower_bound(table.arcLengths.begin(), table.arcLengths.end(), arcLengthM);
    std::size_t seg = it == table.arcLengths.begin()
                          ? 1u
                          : static_cast<std::size_t>(std::distance(table.arcLengths.begin(), it));
    if (seg >= table.points.size()) {
        seg = table.points.size() - 1;
    }
    const double s0 = table.arcLengths[seg - 1];
    const double s1 = table.arcLengths[seg];
    const double segLen = s1 - s0;
    const double u = std::clamp((arcLengthM - s0) / segLen, 0.0, 1.0);
    const auto& p0 = table.points[seg - 1];
    const auto& p1 = table.points[seg];
    const double dx = p1.x - p0.x;
    const double dz = p1.y - p0.y;
    return {p0.x + u * dx,
            p0.y + u * dz,
            {static_cast<float>(dx / segLen), static_cast<float>(dz / segLen)}};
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
    Kit::FieldsOptional(data, {"schema", "kit_id", "id", "slots"}, {"row_step", "storyline"});
    Require(data.at("schema") == "luminumbra.vignette.v1", "unsupported vignette schema");
    Vignette result;
    const auto vignetteId = Kit::Id(data, "id");
    result.m_id = vignetteId;
    result.m_kit = Kit::Id(data, "kit_id");
    Require(result.m_kit == sets.kitId, "vignette kit_id mismatch");
    const auto domain = Rng::for_module(0, result.m_kit, vignetteId, 0, 0).next_u64();
    if (data.contains("row_step")) {
        result.m_rowStep = Count(data.at("row_step"), 65535);
        Require(result.m_rowStep != 0, "zero vignette row step");
    }
    if (data.contains("storyline")) {
        result.m_storyline = ParseStoryline(data.at("storyline"), result.m_id);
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
                                              const SupportQuery& support,
                                              const PlacementContext& context) const {
    const Id key = SiteKey(site, slot.baseline, copy);
    Rng rng(Rng::mix(key));
    const auto jitter = [&rng](double radius) {
        return (2.0 * static_cast<double>(rng.next_unit()) - 1.0) * radius;
    };
    PositionMm anchor{32'000LL * site.cellX + 16'000, 0, 32'000LL * site.cellZ + 16'000};
    if (context.anchorOverride) {
        anchor = *context.anchorOverride;
    }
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
    CheckPositionBounds(piece.position, offset);
    for (std::size_t i = 0; i < anchor.size(); ++i) {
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
        if (context.storyOverrideMask[i]) {
            piece.story[i] = context.storyOverride[i];
        } else {
            piece.story[i] = static_cast<std::uint8_t>(value * 255 + 0.5);
        }
    }
    piece.traceStamps = slot.stamps;
    piece.lootHook = slot.loot;
    return piece;
}

std::vector<VignettePiece> Vignette::cosmetics(const VignetteSite& site,
                                               const SupportQuery& support) const {
    return cosmeticsWithContext(site, support, {});
}

std::vector<VignettePiece> Vignette::cosmeticsWithContext(const VignetteSite& site,
                                                          const SupportQuery& support,
                                                          const PlacementContext& context) const {
    std::vector<VignettePiece> result;
    for (const auto& slot : m_slots) {
        if (!slot.authority) {
            const auto copies = count(slot, site);
            for (std::uint32_t i = 0; i < copies; ++i) {
                auto piece = sample(slot, site, i, support, context);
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
    return placeWithContext(server, defaults, site, support, {});
}

std::string Vignette::placeWithContext(State& server,
                                       const Defaults& defaults,
                                       const VignetteSite& site,
                                       const SupportQuery& support,
                                       const PlacementContext& context) const {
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
            const auto piece = sample(slot, site, i, support, context);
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

Storyline Storyline::Link(std::vector<Vignette> vignettes) {
    Require(vignettes.size() >= 2 && vignettes.size() <= kMaxStorylineLength,
            "storyline requires between 2 and 64 linked vignettes");
    std::set<std::string> knownIds;
    std::set<std::uint32_t> seenOrders;
    Storyline result;
    for (const auto& vignette : vignettes) {
        const auto& link = vignette.storyline();
        if (!link) {
            throw std::invalid_argument("storyline contains an unlinked vignette");
        }
        if (result.m_kit.empty()) {
            result.m_kit = vignette.kitId();
            result.m_storySeed = link->storySeed;
        } else {
            Require(vignette.kitId() == result.m_kit, "storyline kit_id mismatch");
            Require(link->storySeed == result.m_storySeed, "storyline story_seed mismatch");
        }
        Require(knownIds.insert(vignette.id()).second,
                "duplicate vignette id in storyline " + vignette.id());
        Require(seenOrders.insert(link->order).second, "duplicate storyline order");
    }

    std::ranges::sort(vignettes, [](const Vignette& lhs, const Vignette& rhs) {
        const auto& left = lhs.storyline();
        const auto& right = rhs.storyline();
        const std::uint32_t leftOrder = left ? left->order : 0u;
        const std::uint32_t rightOrder = right ? right->order : 0u;
        return leftOrder < rightOrder;
    });

    std::array<bool, 5> seenStory{};
    std::array<bool, 5> seenJitter{};
    for (std::size_t i = 0; i < vignettes.size(); ++i) {
        const auto& link = vignettes[i].storyline();
        if (!link) {
            throw std::invalid_argument("storyline contains an unlinked vignette");
        }
        Require(link->order == static_cast<std::uint32_t>(i),
                "storyline order must be contiguous starting at zero");
        if (link->previous) {
            Require(i > 0, "first storyline vignette cannot declare a previous link");
            Require(knownIds.contains(*link->previous),
                    "unknown storyline previous link " + *link->previous);
            Require(*link->previous == vignettes[i - 1].id(),
                    "broken storyline previous link " + *link->previous);
        }
        if (link->next) {
            Require(i + 1 < vignettes.size(), "last storyline vignette cannot declare a next link");
            Require(knownIds.contains(*link->next), "unknown storyline next link " + *link->next);
            Require(*link->next == vignettes[i + 1].id(),
                    "broken storyline next link " + *link->next);
        }
        if (i + 1 == vignettes.size()) {
            Require(link->traceStamps.empty(),
                    "last storyline vignette cannot declare outgoing trace stamps");
        }
        for (std::size_t channel = 0; channel < result.m_story.size(); ++channel) {
            if (link->hasStory[channel]) {
                if (seenStory[channel]) {
                    Require(result.m_story[channel] == link->story[channel],
                            "conflicting storyline story state");
                } else {
                    result.m_story[channel] = link->story[channel];
                    seenStory[channel] = true;
                    result.m_storyMask[channel] = true;
                }
            }
            if (link->hasStoryJitter[channel]) {
                if (seenJitter[channel]) {
                    Require(result.m_storyJitter[channel] == link->storyJitter[channel],
                            "conflicting storyline story jitter");
                } else {
                    result.m_storyJitter[channel] = link->storyJitter[channel];
                    seenJitter[channel] = true;
                    result.m_storyMask[channel] = true;
                }
            }
        }
    }

    result.m_storyDomain =
        Nonzero(Rng::for_module(0, result.m_kit, result.m_storySeed, 0, 0).next_u64());
    result.m_vignettes = std::move(vignettes);
    return result;
}

std::array<std::uint8_t, 5> Storyline::storyState(const StorylineSite& site) const {
    Require(site.revision != 0, "missing vignette rule revision");
    Rng rng(Rng::seeded(site.seed, site.revision, m_storyDomain ^ site.ordinal).next_u64());
    std::array<std::uint8_t, 5> result{};
    for (std::size_t i = 0; i < result.size(); ++i) {
        const double draw = 2.0 * static_cast<double>(rng.next_unit()) - 1.0;
        if (site.storyOverrideMask[i]) {
            result[i] = site.storyOverride[i];
        } else if (m_storyMask[i]) {
            const double value = std::clamp(m_story[i] + draw * m_storyJitter[i], 0.0, 1.0);
            result[i] = static_cast<std::uint8_t>(value * 255.0 + 0.5);
        }
    }
    return result;
}

std::array<bool, 5> Storyline::storyMask(const StorylineSite& site) const {
    std::array<bool, 5> mask{};
    for (std::size_t i = 0; i < mask.size(); ++i) {
        mask[i] = m_storyMask[i] || site.storyOverrideMask[i];
    }
    return mask;
}

Vignette::PlacementContext Storyline::placementContext(const StorylineSite& site,
                                                       const PositionMm& anchor) const {
    Vignette::PlacementContext context;
    context.anchorOverride = anchor;
    context.storyOverride = storyState(site);
    context.storyOverrideMask = storyMask(site);
    return context;
}

std::vector<StorylineNode> Storyline::plan(const StorylineSite& site,
                                           std::span<const glm::dvec2> spline) const {
    Require(site.revision != 0, "missing vignette rule revision");
    Require(m_vignettes.size() >= 2, "uninitialized storyline");
    const auto table = BuildSplineTable(spline);
    const double totalLength = table.arcLengths.back();
    const double denominator = static_cast<double>(m_vignettes.size() - 1);
    std::vector<StorylineNode> nodes;
    nodes.reserve(m_vignettes.size());
    for (std::size_t i = 0; i < m_vignettes.size(); ++i) {
        const double arcLength = totalLength * (static_cast<double>(i) / denominator);
        const auto sample = SampleSplineAt(table, arcLength);
        const PositionMm anchor{Millimetres(sample.x), 0, Millimetres(sample.z)};
        StorylineNode node;
        node.vignetteId = m_vignettes[i].id();
        node.order = static_cast<std::uint32_t>(i);
        node.arcLengthM = arcLength;
        node.anchor = anchor;
        node.direction = sample.direction;
        node.site = VignetteSite{
            site.seed, site.revision, FloorCell(anchor[0]), FloorCell(anchor[2]), site.ordinal};
        nodes.push_back(std::move(node));
    }
    return nodes;
}

std::vector<StorylineResolvedNode> Storyline::cosmetics(const StorylineSite& site,
                                                        std::span<const glm::dvec2> spline,
                                                        const SupportQuery& support) const {
    const auto nodes = plan(site, spline);
    std::vector<StorylineResolvedNode> result;
    result.reserve(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto context = placementContext(site, nodes[i].anchor);
        result.push_back(
            {nodes[i], m_vignettes[i].cosmeticsWithContext(nodes[i].site, support, context)});
    }
    return result;
}

std::vector<StorylineTraceStamp> Storyline::traceStamps(const StorylineSite& site,
                                                        std::span<const glm::dvec2> spline,
                                                        const SupportQuery& support,
                                                        double spacingM) const {
    Require(std::isfinite(spacingM) && spacingM >= 0.25 && spacingM <= 64.0,
            "invalid storyline trace spacing");
    Require(site.revision != 0, "missing vignette rule revision");
    Require(m_vignettes.size() >= 2, "uninitialized storyline");
    const auto table = BuildSplineTable(spline);
    const auto nodes = plan(site, spline);
    const auto chainStory = storyState(site);
    std::vector<StorylineTraceStamp> result;
    for (std::size_t i = 0; i + 1 < m_vignettes.size(); ++i) {
        const auto& link = m_vignettes[i].storyline();
        if (!link || link->traceStamps.empty()) {
            continue;
        }
        const double startS = nodes[i].arcLengthM;
        const double endS = nodes[i + 1].arcLengthM;
        const double spanLength = endS - startS;
        const auto rawSteps = static_cast<std::size_t>(std::floor(spanLength / spacingM));
        const std::size_t steps = std::max<std::size_t>(1, rawSteps);
        Require(steps <= kMaxTraceStamps && link->traceStamps.size() <= kMaxTraceStamps / steps &&
                    result.size() <= kMaxTraceStamps - steps * link->traceStamps.size(),
                "storyline exceeds trace stamp budget");
        for (std::size_t step = 0; step < steps; ++step) {
            const double arcS = startS + spanLength * (static_cast<double>(step) + 0.5) /
                                             static_cast<double>(steps);
            const auto sample = SampleSplineAt(table, arcS);
            const PositionMm query{Millimetres(sample.x), 0, Millimetres(sample.z)};
            for (const auto& stampName : link->traceStamps) {
                const auto resolved = support(SupportRule::Ground, stampName, query);
                if (!resolved.has_value()) {
                    continue;
                }
                CheckPositionBounds(*resolved, {});
                result.push_back({stampName,
                                  static_cast<std::uint32_t>(i),
                                  static_cast<std::uint32_t>(i + 1),
                                  arcS,
                                  *resolved,
                                  sample.direction,
                                  chainStory});
            }
        }
    }
    return result;
}

std::vector<std::string> Storyline::place(State& server,
                                          const Defaults& defaults,
                                          const StorylineSite& site,
                                          std::span<const glm::dvec2> spline,
                                          const SupportQuery& support) const {
    const auto nodes = plan(site, spline);
    State staged = server;
    std::vector<std::string> deltas;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto context = placementContext(site, nodes[i].anchor);
        auto wire =
            m_vignettes[i].placeWithContext(staged, defaults, nodes[i].site, support, context);
        if (!wire.empty()) {
            deltas.push_back(std::move(wire));
        }
    }
    server = std::move(staged);
    return deltas;
}

std::vector<StorylineResolvedNode> Storyline::authority(const State& state,
                                                        const StorylineSite& site,
                                                        std::span<const glm::dvec2> spline) const {
    const auto nodes = plan(site, spline);
    std::vector<StorylineResolvedNode> result;
    result.reserve(nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        result.push_back({nodes[i], m_vignettes[i].authority(state, nodes[i].site)});
    }
    return result;
}

} // namespace Luminumbra::Props
