#include "EcotopeInternal.h"

#include "../authoring/KitJson.h"
#include "../core/IntegerPrimitives.h"
#include "../props/PropCodec.h"

#include <algorithm>
#include <bit>
#include <map>
#include <utility>

namespace Luminumbra::World {
namespace {
using Authoring::KitJson::Fields;
using Authoring::KitJson::FieldsOptional;
using Authoring::KitJson::Id;
using Authoring::KitJson::Identifier;
using Authoring::KitJson::Json;
using Authoring::KitJson::Names;
using Authoring::KitJson::Number;
using Authoring::KitJson::Parse;
using Authoring::KitJson::Require;
using luminumbra::mods::ModPackage;
using luminumbra::mods::ModTier;
constexpr auto cell = EcotopePlacement::cellMetres;

int Unsigned(const Json& row, const char* key, int low, int high) {
    const auto& value = row.at(key);
    Require(value.is_number_unsigned() &&
                value.get<std::uint64_t>() >= static_cast<std::uint64_t>(low) &&
                value.get<std::uint64_t>() <= static_cast<std::uint64_t>(high),
            std::string("invalid ecotope ") + key);
    return value.get<int>();
}

constexpr auto influenceFields = std::to_array<std::string_view>(
    {"near:road", "near:log", "near:water", "near:structure", "trodden"});

std::size_t Field(const Json& value) {
    const auto name = value.get<std::string>();
    const auto it = std::find(influenceFields.begin(), influenceFields.end(), name);
    Require(it != influenceFields.end(), "unknown influence field " + name);
    return static_cast<std::size_t>(it - influenceFields.begin());
}

// Compile the intersection once. An empty result suppresses the candidate before
// influence stamping, without consuming another rule's ordinals or retrying a draw.
std::shared_ptr<const Authoring::VariationSet>
CultureVariations(const Authoring::VariationSet& source, const CultureKit* kit, bool matches) {
    auto choices = std::make_shared<Authoring::VariationSet>();
    if (matches && kit) {
        for (const auto& member : source.pool) {
            if (member.weight > 0 && kit->props.contains(member.part)) {
                choices->totalWeight += member.weight;
                choices->pool.push_back({member.part, member.weight, choices->totalWeight});
            }
        }
        for (auto& member : choices->pool) {
            member.upperBound /= choices->totalWeight;
        }
    }
    return choices;
}

ModPackage Package(const std::string& id, ModTier tier, std::string_view bytes) {
    ModPackage package;
    package.manifest.id = "ecotope." + id;
    package.manifest.version = "1.0.0";
    package.manifest.tier = tier;
    const auto digest = Props::Digest(bytes);
    const auto nibble = [](char c) {
        return c <= '9' ? c - '0' : c - 'a' + 10;
    };
    for (std::size_t i = 0; i < package.content_hash.size(); ++i) {
        package.content_hash[i] =
            static_cast<std::uint8_t>(16 * nibble(digest[2 * i]) + nibble(digest[2 * i + 1]));
    }
    return package;
}
} // namespace

EcotopeRules EcotopeRules::Load(std::span<const std::filesystem::path> paths,
                                const BiomeTable& biomes,
                                const Authoring::VariationSets& pools,
                                const Classify& classify,
                                const WorldgenFileReader& read) {
    Require(paths.size() <= 64, "too many ecotope files");
    std::vector<std::string> files;
    for (const auto& path : paths) {
        auto& bytes = files.emplace_back();
        Require(read(path, bytes), "cannot read ecotope file " + path.string());
        Require(bytes.size() <= maxFileBytes, "ecotope file exceeds 64 KiB");
        if (path.extension() == ".luau") {
            try {
                bytes = LowerLuau(bytes);
            } catch (const std::invalid_argument& error) {
                throw std::invalid_argument(path.string() + ": " + error.what());
            }
        }
    }
    return Compile(files, biomes, pools, classify);
}

EcotopeRules EcotopeRules::Compile(std::span<const std::string> files,
                                   const BiomeTable& biomes,
                                   const Authoring::VariationSets& pools,
                                   const Classify& classify) try {
    Require(files.size() <= 64, "too many ecotope files");
    Require(files.empty() || (biomes.ok() && classify),
            "ecotope rules require biomes and part tiers");
    auto result = std::make_shared<Program>();
    result->kit = pools.kitId;
    std::map<std::string, Json> ordered;
    for (const auto& file : files) {
        Require(file.size() <= maxFileBytes, "ecotope file exceeds 64 KiB");
        auto document = Parse(file);
        const auto id = Id(document, "id");
        Require(ordered.try_emplace(id, std::move(document)).second,
                "duplicate ecotope file " + id);
    }
    int serverOrdinal = 0;
    int clientOrdinal = 0;
    for (auto& [id, root] : ordered) {
        Fields(root, {"schema", "kit_id", "id", "tier", "ecotopes"});
        Require(root.at("schema") == "luminumbra.ecotope.v1", "unsupported ecotope schema");
        Require(Id(root, "kit_id") == pools.kitId, "ecotope kit_id mismatch");
        const auto tierName = root.at("tier").get<std::string>();
        Require(tierName == "sim_data" || tierName == "client_cosmetic", "invalid ecotope tier");
        const bool server = tierName == "sim_data";
        const auto tier = server ? ModTier::SimData : ModTier::ClientCosmetic;
        auto& ordinal = server ? serverOrdinal : clientOrdinal;
        auto& rows = root.at("ecotopes");
        Require(rows.is_array() && !rows.empty(), "expected ecotopes");
        Names ids;
        Names referenced;
        const auto start = result->rules.size();
        for (auto& row : rows) {
            Fields(row, {"id", "biome", "channel", "cultures", "rules"});
            const auto ecotope = id + "/" + Id(row, "id");
            Require(ids.insert(ecotope).second, "duplicate ecotope");
            const auto biome = Id(row, "biome");
            const auto& definitions = biomes.biomes();
            const auto found =
                std::find_if(definitions.begin(), definitions.end(), [&](const auto& definition) {
                    return definition.name == biome;
                });
            Require(found != definitions.end(), "unknown ecotope biome " + biome);
            Program::Rule base;
            base.tier = tier;
            base.biome = found->id;
            base.channel = static_cast<std::size_t>(Unsigned(row, "channel", 0, 7));
            const auto& cultures = row.at("cultures");
            Require(cultures.is_array() && cultures.size() <= 32, "invalid culture filter");
            Names unique;
            for (const auto& item : cultures) {
                const auto name = item.get<std::string>();
                Require(Identifier(name) && unique.insert(name).second, "invalid culture " + name);
                if (biomes.has_cultures()) {
                    Require(biomes.knows_culture(name), "unknown ecotope culture " + name);
                } else {
                    base.cultures.push_back(name);
                }
            }
            const auto* kit = biomes.culture_for(found->id);
            const bool matches = kit && kit->kit_id == pools.kitId &&
                                 (unique.empty() || unique.contains(kit->key));
            auto& rules = row.at("rules");
            Require(rules.is_array() && !rules.empty(), "expected ecotope rules");
            std::size_t index = 0;
            for (auto& spec : rules) {
                FieldsOptional(spec,
                               {"pass",
                                "pool",
                                "attempts",
                                "density",
                                "requires",
                                "excludes",
                                "falloff",
                                "writes"},
                               {"at"});
                auto rule = base;
                rule.pass = static_cast<EcotopePass>(Unsigned(spec, "pass", 0, 5));
                Require(!server || rule.pass != EcotopePass::GroundCover,
                        "ground cover must be client_cosmetic");
                rule.pool = Id(spec, "pool");
                const auto variation = pools.sets.find(rule.pool);
                Require(variation != pools.sets.end() && variation->second,
                        "unknown variation_set pool " + rule.pool);
                rule.variations = variation->second;
                if (referenced.insert(rule.pool).second) {
                    Require(!rule.variations->pool.empty() && rule.variations->pool.size() <= 256,
                            "ecotope variation pool must have 1 to 256 parts");
                    for (const auto& member : rule.variations->pool) {
                        Require(classify(member.part) == tier,
                                "ecotope tier mismatch for " + member.part);
                    }
                }
                if (kit || (biomes.has_cultures() && !unique.empty())) {
                    rule.variations = CultureVariations(*rule.variations, kit, matches);
                }
                rule.attempts = Unsigned(spec, "attempts", 1, 64);
                rule.ordinal = ordinal;
                ordinal += rule.attempts;
                Require(serverOrdinal + clientOrdinal <= EcotopePlacement::candidatesPerCell,
                        "ecotope rules exceed 64 candidates per 32 m cell");
                auto& density = spec.at("density");
                const double densityValue = Number(density, 0, 1, "density");
                rule.density = static_cast<std::uint32_t>(densityValue * 16777216.0);
                // Luau has one numeric type. Spell integral densities identically
                // for JSON inputs such as 1.0 and -0.0 without rounding fractions.
                if (densityValue == 0 || densityValue == 1) {
                    density = static_cast<unsigned>(densityValue);
                }
                Require(spec.contains("at") == (rule.pass == EcotopePass::Authored),
                        "only pass zero requires an authored position");
                if (spec.contains("at")) {
                    const auto& at = spec.at("at");
                    Require(rule.attempts == 1 && at.is_array() && at.size() == 2,
                            "authored sites need one attempt and an XZ pair");
                    for (const auto& coord : at) {
                        const auto position = Number(coord, -999999, 999999, "authored coordinate");
                        Require(coord.is_number_integer() && static_cast<int>(position) % 2 != 0,
                                "authored sites use 2 m sample centres");
                    }
                    rule.anchor = at.get<std::array<int, 2>>();
                }
                const auto& writes = spec.at("writes");
                Require(writes.is_array() && writes.size() <= Program::fields,
                        "invalid field writes");
                for (const auto& value : writes) {
                    const auto field = Field(value);
                    Require(std::find(rule.writes.begin(), rule.writes.end(), field) ==
                                rule.writes.end(),
                            "duplicate influence field write");
                    rule.writes.push_back(field);
                }
                const auto conditions = [&](const char* key, Program::Mode mode) {
                    const auto& list = spec.at(key);
                    Require(list.is_array() && list.size() <= 8, "invalid ecotope condition list");
                    for (const auto& value : list) {
                        Program::Condition condition;
                        condition.mode = mode;
                        if (value.contains("field")) {
                            Fields(value, {"field", "radius_m"});
                            condition.field = Field(value.at("field"));
                        } else {
                            Fields(value, {"pool", "radius_m"});
                            Require(
                                value.at("radius_m") <= cell,
                                "radius exceeds the one-cell (32 m) halo; use an influence field");
                            Require(mode != Program::Mode::Falloff,
                                    "falloff needs an influence field");
                            condition.pool = Id(value, "pool");
                            Require(pools.sets.contains(condition.pool),
                                    "unknown halo pool " + condition.pool);
                        }
                        condition.radius = Unsigned(value, "radius_m", 1, 120);
                        rule.conditions.push_back(condition);
                    }
                };
                conditions("requires", Program::Mode::Require);
                conditions("excludes", Program::Mode::Exclude);
                conditions("falloff", Program::Mode::Falloff);
                rule.description = result->descriptions.size();
                Names channels;
                for (const auto field : rule.writes)
                    channels.emplace(influenceFields.at(field));
                for (const auto& condition : rule.conditions) {
                    if (condition.pool.empty())
                        channels.emplace(influenceFields.at(condition.field));
                }
                result->descriptions.push_back(
                    {ecotope, index++, rule.pool, rule.pass, {channels.begin(), channels.end()}});
                result->rules.push_back(std::move(rule));
            }
        }
        // Pin only the pools used by this file. A cosmetic sidecar edit cannot
        // perturb the server's revision even when both tiers share a kit.
        const auto& bytes = result->canonicalFiles.emplace_back(root.dump());
        Require(bytes.size() <= maxFileBytes, "canonical ecotope file exceeds 64 KiB");
        Props::Codec::Writer content;
        content.blob(bytes, maxFileBytes);
        for (const auto& pool : referenced) {
            content.id(pool);
            const auto& members = pools.sets.at(pool)->pool;
            content.put(static_cast<std::uint64_t>(members.size()));
            for (const auto& member : members) {
                content.id(member.part);
                content.put(std::bit_cast<std::uint64_t>(member.weight));
            }
        }
        if (biomes.has_cultures()) {
            // Pin effective choices in rule order. Only membership can change here,
            // since the original pool already pins every weight.
            for (auto i = start; i < result->rules.size(); ++i) {
                const auto& members = result->rules[i].variations->pool;
                content.put(static_cast<std::uint64_t>(members.size()));
                for (const auto& member : members) {
                    content.id(member.part);
                }
            }
        }
        const auto package = Package(id, tier, content.bytes);
        const auto& hash = package.content_hash;
        const auto revision = Core::Fnv1a64(hash.data(), hash.size(), Core::kFnv1a64StandardBasis);
        for (auto i = start; i < result->rules.size(); ++i) {
            result->rules[i].revision = revision == 0 ? 1 : revision;
        }
        result->packages.push_back(package);
    }
    result->link();
    EcotopeRules admitted;
    admitted.program = std::move(result);
    return admitted;
} catch (const Json::exception& error) {
    throw std::invalid_argument(std::string("invalid ecotope JSON: ") + error.what());
}

std::span<const EcotopeRuleInfo> EcotopeRules::descriptions() const {
    if (!program)
        return {};
    return program->descriptions;
}

std::span<const std::string> EcotopeRules::canonicalFiles() const {
    if (!program) {
        return {};
    }
    return program->canonicalFiles;
}

void EcotopeRules::Program::link() {
    std::array<int, passes> serverPadding{}, clientPadding{};
    for (auto& reader : rules) {
        auto& padding = reader.tier == Tier::SimData ? serverPadding : clientPadding;
        auto& margin = padding[static_cast<std::size_t>(reader.pass)];
        for (auto& condition : reader.conditions) {
            const bool direct = !condition.pool.empty();
            for (const auto& writer : rules) {
                const auto& writes = writer.writes;
                const bool matches =
                    direct
                        ? writer.pool == condition.pool
                        : std::find(writes.begin(), writes.end(), condition.field) != writes.end();
                if (matches && (reader.tier != Tier::SimData || writer.tier == Tier::SimData)) {
                    Require(writer.pass < reader.pass,
                            "influence must be written in an earlier pass");
                }
            }
            if (direct) {
                const auto it = std::find_if(masks.begin(), masks.end(), [&](const Mask& mask) {
                    return mask.pool == condition.pool && mask.radius == condition.radius;
                });
                condition.mask = static_cast<std::size_t>(it - masks.begin());
                if (it == masks.end()) {
                    Require(masks.size() < 8, "too many distinct halo masks");
                    masks.push_back({condition.pool, condition.radius});
                }
                margin = std::max(margin, 1);
            } else {
                // Include the texel edge in the radius for conservative exclusions.
                const int metres = condition.radius + 3;
                reach[condition.field] = std::max(reach[condition.field], metres);
                margin = std::max(margin, (metres + cell - 1) / cell);
            }
        }
    }
    for (std::size_t i = 0; i < passes; ++i) {
        serverHalo += serverPadding[i];
        clientHalo += clientPadding[i];
    }
    std::stable_sort(
        rules.begin(), rules.end(), [](const Rule& a, const Rule& b) { return a.pass < b.pass; });
}

luminumbra::mods::ModSetIdentity
EcotopeRules::authorityIdentity(std::span<const ModPackage> base) const {
    std::vector<ModPackage> packages(base.begin(), base.end());
    if (program) {
        for (const auto& package : program->packages) {
            if (package.manifest.tier == ModTier::SimData) {
                packages.push_back(package);
            }
        }
    }
    luminumbra::mods::ModSolution solution;
    std::string error;
    if (!luminumbra::mods::ModDependencySolver::Solve(packages, solution, error)) {
        throw std::invalid_argument(error);
    }
    return solution.identity;
}

} // namespace Luminumbra::World
