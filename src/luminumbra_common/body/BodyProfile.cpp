#include "body/BodyProfile.h"

#include "animation/RigCompanion.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <initializer_list>
#include <map>
#include <new>
#include <optional>
#include <set>

namespace luminumbra::body {
namespace {

using Json = nlohmann::json;

constexpr std::size_t kMaxJsonDepth = 16;
constexpr std::size_t kMaxDocumentFeatures = 64;
constexpr std::size_t kMaxMaterials = 16;
constexpr std::size_t kMaxClips = 64;
constexpr std::size_t kMaxTextLength = 128;
static_assert(kFeatureIdLengthCeiling <= kMaxTextLength, "an ID must fit the text bound");
constexpr std::int64_t kMaxCost = 1'000'000'000;

struct Refusal {
    std::string rule;
    std::string message;
};

[[noreturn]] void Refuse(const char* rule, std::string message) {
    throw Refusal{rule, std::move(message)};
}

void Require(bool ok, const char* rule, const std::string& message) {
    if (!ok) {
        Refuse(rule, message);
    }
}

// ---- strict JSON ------------------------------------------------------------

Json ParseStrict(std::string_view text, const char* what) {
    Require(!text.empty() && text.size() <= kMaxProfileDocumentBytes,
            "profile.json",
            std::string(what) + " size is out of range");
    std::vector<std::set<std::string>> keys;
    try {
        Json doc = Json::parse(
            text.begin(), text.end(), [&](int depth, Json::parse_event_t event, Json& value) {
                Require(depth <= static_cast<int>(kMaxJsonDepth),
                        "profile.json",
                        std::string(what) + " nesting exceeds the limit");
                if (event == Json::parse_event_t::object_start) {
                    keys.emplace_back();
                }
                if (event == Json::parse_event_t::key) {
                    Require(keys.back().insert(value.get<std::string>()).second,
                            "profile.duplicate_key",
                            std::string(what) + " repeats key " + value.get<std::string>());
                }
                if (event == Json::parse_event_t::object_end) {
                    keys.pop_back();
                }
                return true;
            });
        Require(doc.is_object(), "profile.json", std::string(what) + " must be an object");
        return doc;
    } catch (const Json::exception& e) {
        Refuse("profile.json", std::string(what) + " is malformed JSON: " + e.what());
    }
}

void Keys(const Json& object,
          std::initializer_list<std::string_view> allowed,
          std::initializer_list<std::string_view> required,
          const std::string& context) {
    Require(object.is_object(), "profile.field", context + " must be an object");
    for (const auto& [key, value] : object.items()) {
        (void)value;
        Require(std::find(allowed.begin(), allowed.end(), key) != allowed.end(),
                "profile.field",
                context + " has unknown field " + key);
    }
    for (const std::string_view key : required) {
        Require(object.contains(std::string(key)),
                "profile.field",
                context + " is missing field " + std::string(key));
    }
}

std::int64_t Int(const Json& value, const std::string& what, std::int64_t lo, std::int64_t hi) {
    Require(value.is_number_integer(), "profile.number", what + " must be an integer");
    Require(!value.is_number_unsigned() ||
                value.get<std::uint64_t>() <= static_cast<std::uint64_t>(INT64_MAX),
            "profile.number",
            what + " is out of range");
    const std::int64_t v = value.get<std::int64_t>();
    Require(v >= lo && v <= hi, "profile.number", what + " is out of range");
    return v;
}

const std::string& Str(const Json& value, const std::string& what) {
    Require(value.is_string(), "profile.field", what + " must be a string");
    const auto& s = value.get_ref<const std::string&>();
    Require(s.size() <= kMaxTextLength, "profile.field", what + " is too long");
    return s;
}

bool Bool(const Json& value, const std::string& what) {
    Require(value.is_boolean(), "profile.field", what + " must be a boolean");
    return value.get<bool>();
}

// The session caps of the compile in progress on this thread. CompileImpl sets
// them before parsing anything and every parser runs inside it.
FeatureCaps& SessionCaps() noexcept {
    static thread_local FeatureCaps caps;
    return caps;
}

bool IsIdentifier(std::string_view s) {
    if (s.empty() || s.size() > SessionCaps().id_length) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
               c == '-' || c == ':';
    });
}

std::string Identifier(const Json& value, const std::string& what) {
    const std::string& s = Str(value, what);
    Require(IsIdentifier(s), "profile.id", what + " is not a valid identifier");
    return s;
}

bool IsHexDigest(std::string_view s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](unsigned char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

// A set of identifiers: sorted, unique, bounded.
std::vector<std::string> IdSet(const Json& value, const std::string& what, std::size_t limit) {
    Require(value.is_array(), "profile.field", what + " must be an array");
    Require(value.size() <= limit, "profile.count", what + " has too many entries");
    std::vector<std::string> out;
    out.reserve(value.size());
    for (const Json& item : value) {
        out.push_back(Identifier(item, what));
    }
    std::sort(out.begin(), out.end());
    Require(std::adjacent_find(out.begin(), out.end()) == out.end(),
            "profile.duplicate",
            what + " repeats an entry");
    return out;
}

template<typename T, std::size_t N>
std::uint32_t Flags(const Json& value,
                    const std::string& what,
                    const std::array<std::pair<std::string_view, T>, N>& table) {
    const std::vector<std::string> names = IdSet(value, what, N);
    std::uint32_t bits = 0;
    for (const std::string& name : names) {
        const auto it = std::find_if(
            table.begin(), table.end(), [&](const auto& entry) { return entry.first == name; });
        Require(it != table.end(), "profile.field", what + " has unknown entry " + name);
        bits |= static_cast<std::uint32_t>(it->second);
    }
    return bits;
}

constexpr std::array<std::pair<std::string_view, RigPlan>, 4> kPlans{{
    {"biped", RigPlan::Biped},
    {"quadruped", RigPlan::Quadruped},
    {"fish", RigPlan::Fish},
    {"bird", RigPlan::Bird},
}};

constexpr std::array<std::pair<std::string_view, std::uint32_t>, 6> kCapabilities{{
    {"view", kCapView},
    {"item_use", kCapItemUse},
    {"biped_gait", kCapBipedGait},
    {"quadruped_gait", kCapQuadrupedGait},
    {"lift", kCapLift},
    {"swim", kCapSwim},
}};

constexpr std::array<std::pair<std::string_view, std::uint32_t>, 3> kMedia{{
    {"ground", kMediumGround},
    {"water", kMediumWater},
    {"air", kMediumAir},
}};

constexpr std::array<std::pair<std::string_view, std::uint32_t>, 4> kCameras{{
    {"first_person", kCameraFirstPerson},
    {"third_person", kCameraThirdPerson},
    {"free_look", kCameraFreeLook},
    {"fixed", kCameraFixed},
}};

constexpr auto kWrites = std::to_array<std::pair<std::string_view, std::uint32_t>>({
    {"root", kWriteRoot},
    {"posture", kWritePosture},
    {"gait", kWriteGait},
    {"action", kWriteAction},
    {"camera", kWriteCamera},
    {"additive", kWriteAdditive},
    {"constraint", kWriteConstraint},
    {"cost", kWriteCost},
});

// Parameter names carry their unit as a suffix so a value is never read in the
// wrong unit. Longest suffixes first.
constexpr auto kParamUnits = std::to_array<std::string_view>(
    {"_mm_s2", "_mm_s", "_mm", "_g", "_ticks", "_ppm", "_mdeg", "_count", "_flag"});

bool HasUnitSuffix(std::string_view name) {
    return std::any_of(kParamUnits.begin(), kParamUnits.end(), [&](std::string_view unit) {
        return name.size() > unit.size() && name.substr(name.size() - unit.size()) == unit;
    });
}

std::string_view NamespaceName(std::uint8_t verb_namespace) {
    if (verb_namespace == verbs::kCore) {
        return "core";
    }
    if (verb_namespace == verbs::kHandling) {
        return "handling";
    }
    return "module";
}

// ---- layering -----------------------------------------------------------------

struct Document {
    Json json;
    std::string id;
    std::string base;
};

Document ReadProfileDocument(std::string_view text, const char* what) {
    Document doc{ParseStrict(text, what), {}, {}};
    Keys(doc.json,
         {"schema",
          "id",
          "revision",
          "base",
          "rig",
          "physical",
          "capabilities",
          "features",
          "policy",
          "limits",
          "presentation"},
         {"schema", "id"},
         what);
    Require(Str(doc.json.at("schema"), "schema") == kProfileSchema,
            "profile.schema",
            std::string(what) + " has an unsupported schema");
    doc.id = Identifier(doc.json.at("id"), "profile id");
    if (doc.json.contains("base")) {
        doc.base = Identifier(doc.json.at("base"), "base");
    }
    return doc;
}

void MergeObject(Json& into,
                 const Json& from,
                 std::initializer_list<std::string_view> allowed,
                 const std::string& context) {
    Keys(from, allowed, {}, context);
    for (const auto& [key, value] : from.items()) {
        into[key] = value;
    }
}

// Features keyed by ID. A later layer overrides field by field (parameters by
// name); `"enabled": false` removes the feature and records the disable.
using FeatureMap = std::map<std::string, Json>;

void MergeFeatures(FeatureMap& features,
                   std::map<std::string, std::string>& removed,
                   const Json& list,
                   const std::string& layer) {
    Require(list.is_array(), "profile.field", "features must be an array");
    Require(list.size() <= kMaxDocumentFeatures, "profile.count", "features has too many entries");
    std::set<std::string> seen;
    for (const Json& entry : list) {
        Require(entry.is_object() && entry.contains("id"),
                "profile.field",
                "feature entries must be objects with an id");
        const std::string id = Identifier(entry.at("id"), "feature id");
        Require(
            seen.insert(id).second, "profile.duplicate", layer + " lists feature " + id + " twice");
        const bool disable = entry.contains("enabled") && entry.at("enabled").is_boolean() &&
                             !entry.at("enabled").get<bool>();
        if (disable) {
            Keys(entry, {"id", "enabled"}, {}, "feature " + id);
            features.erase(id);
            removed[id] = layer;
            continue;
        }
        Json& merged = features[id];
        if (merged.is_null()) {
            merged = Json::object();
        }
        removed.erase(id);
        for (const auto& [key, value] : entry.items()) {
            if (key == "params" && value.is_object() && merged.contains("params") &&
                merged.at("params").is_object()) {
                for (const auto& [name, param] : value.items()) {
                    merged["params"][name] = param;
                }
            } else {
                merged[key] = value;
            }
        }
    }
}

struct Layered {
    Json rig = Json::object();
    Json physical = Json::object();
    std::optional<Json> capabilities;
    FeatureMap features;
    std::map<std::string, std::string> removed;
    Json policy = Json::object();
    Json limits = Json::object();
    Json presentation = Json::object();
};

void ApplyLayer(Layered& state, const Document& doc) {
    const Json& j = doc.json;
    const std::string layer = "profile " + doc.id;
    if (j.contains("rig")) {
        MergeObject(state.rig, j.at("rig"), {"plan", "authority"}, "rig");
    }
    if (j.contains("physical")) {
        MergeObject(state.physical,
                    j.at("physical"),
                    {"height_mm", "radius_mm", "step_mm", "mass_g", "media", "materials"},
                    "physical");
    }
    if (j.contains("capabilities")) {
        state.capabilities = j.at("capabilities");
    }
    if (j.contains("features")) {
        MergeFeatures(state.features, state.removed, j.at("features"), layer);
    }
    if (j.contains("policy")) {
        MergeObject(state.policy, j.at("policy"), {"camera", "assist_max_ppm"}, "policy");
    }
    if (j.contains("limits")) {
        MergeObject(state.limits,
                    j.at("limits"),
                    {"modules",
                     "queued_edges",
                     "edges_per_command",
                     "command_bytes",
                     "state_bytes",
                     "queries_per_tick"},
                    "limits");
    }
    if (j.contains("presentation")) {
        MergeObject(state.presentation,
                    j.at("presentation"),
                    {"clips", "retarget", "comfort_gain_ppm"},
                    "presentation");
    }
}

// ---- resolution -------------------------------------------------------------

struct Candidate {
    ResolvedFeature feature;
    std::vector<std::string> role_names;
    std::vector<std::string> socket_names;
};

std::uint16_t U16(const Json& value, const std::string& what, std::int64_t lo, std::int64_t hi) {
    return static_cast<std::uint16_t>(Int(value, what, lo, hi));
}

Candidate ReadFeature(const std::string& id, const Json& j) {
    const std::string ctx = "feature " + id;
    Keys(j,
         {"id",       "enabled",  "module", "api",     "state",        "residency",
          "phase",    "writes",   "after",  "before",  "requires",     "excludes",
          "services", "provides", "roles",  "sockets", "capabilities", "verbs",
          "params",   "queries",  "events", "cost",    "optional"},
         {"module", "api", "phase"},
         ctx);
    Candidate c;
    ResolvedFeature& f = c.feature;
    f.id = id;
    if (j.contains("enabled")) {
        (void)Bool(j.at("enabled"), ctx + " enabled");
    }
    f.module = U16(j.at("module"), ctx + " module", 1, 0xFFFF);

    const Json& api = j.at("api");
    Keys(api, {"major", "minor"}, {"major", "minor"}, ctx + " api");
    f.api_major = U16(api.at("major"), ctx + " api major", 0, 0xFFFF);
    f.api_minor = U16(api.at("minor"), ctx + " api minor", 0, 0xFFFF);
    Require(f.api_major == kFeatureApiMajor && f.api_minor <= kFeatureApiMinor,
            "feature.version",
            ctx + " declares an unsupported feature API version");

    if (j.contains("state")) {
        const Json& state = j.at("state");
        Keys(state, {"schema", "bytes"}, {"schema", "bytes"}, ctx + " state");
        f.state_schema = U16(state.at("schema"), ctx + " state schema", 0, 0xFFFF);
        f.state_bytes = U16(state.at("bytes"),
                            ctx + " state bytes",
                            0,
                            static_cast<std::int64_t>(SessionCaps().state_bytes));
    }
    if (j.contains("residency")) {
        const std::string residency = Str(j.at("residency"), ctx + " residency");
        Require(residency == "authority" || residency == "cosmetic",
                "feature.residency",
                ctx + " has an unknown residency");
        f.residency =
            residency == "authority" ? FeatureResidency::Authority : FeatureResidency::Cosmetic;
    }
    const std::string phase = Str(j.at("phase"), ctx + " phase");
    const auto phase_it = std::find(kFeaturePhases.begin(), kFeaturePhases.end(), phase);
    Require(phase_it != kFeaturePhases.end(), "feature.phase", ctx + " has an unknown phase");
    f.phase = static_cast<std::uint8_t>(phase_it - kFeaturePhases.begin());

    if (j.contains("writes")) {
        f.writes = Flags(j.at("writes"), ctx + " writes", kWrites);
    }
    if (f.residency == FeatureResidency::Cosmetic) {
        Require(f.writes == 0 && f.state_bytes == 0,
                "feature.residency",
                ctx + " is cosmetic but writes authority state");
    }
    const auto list = [&](const char* key, std::vector<std::string>& out) {
        if (j.contains(key)) {
            out = IdSet(j.at(key), ctx + " " + key, kMaxFeatureLinks);
        }
    };
    list("after", f.after);
    list("before", f.before);
    list("requires", f.requires_features);
    list("excludes", f.excludes);
    list("services", f.services);
    list("provides", f.provides);
    list("roles", c.role_names);
    list("sockets", c.socket_names);
    for (const auto* links : {&f.after, &f.before, &f.requires_features, &f.excludes}) {
        Require(!std::binary_search(links->begin(), links->end(), id),
                "feature.self",
                ctx + " refers to itself");
    }
    if (j.contains("capabilities")) {
        f.capabilities = Flags(j.at("capabilities"), ctx + " capabilities", kCapabilities);
    }
    if (j.contains("verbs")) {
        const std::vector<std::string> names =
            IdSet(j.at("verbs"), ctx + " verbs", kVerbTable.size() + 1);
        for (const std::string& name : names) {
            if (name == "module") {
                f.module_verbs = true;
                continue;
            }
            bool found = false;
            for (std::size_t i = 0; i < kVerbTable.size(); ++i) {
                const VerbSpec& spec = kVerbTable[i];
                if (name == std::string(NamespaceName(spec.verb_namespace)) + "." + spec.name) {
                    f.verbs |= 1ull << i;
                    found = true;
                }
            }
            Require(found, "feature.verb", ctx + " names unknown verb " + name);
        }
        Require(f.residency == FeatureResidency::Authority || (f.verbs == 0 && !f.module_verbs),
                "feature.residency",
                ctx + " is cosmetic but handles verbs");
    }
    if (j.contains("params")) {
        const Json& params = j.at("params");
        Require(params.is_object(), "profile.field", ctx + " params must be an object");
        Require(params.size() <= kMaxFeatureParams, "profile.count", ctx + " has too many params");
        for (const auto& [name, value] : params.items()) {
            Require(IsIdentifier(name) && HasUnitSuffix(name),
                    "feature.param",
                    ctx + " param " + name + " needs an explicit unit suffix");
            f.params.push_back({name, Int(value, ctx + " param " + name, INT32_MIN, INT32_MAX)});
        }
        // Json objects iterate in key order already; keep the invariant explicit.
        std::sort(f.params.begin(), f.params.end(), [](const auto& a, const auto& b) {
            return a.name < b.name;
        });
    }
    if (j.contains("queries")) {
        f.queries = U16(
            j.at("queries"), ctx + " queries", 0, static_cast<std::int64_t>(kMaxFeatureQueries));
    }
    if (j.contains("events")) {
        f.events = U16(
            j.at("events"), ctx + " events", 0, static_cast<std::int64_t>(SessionCaps().events));
    }
    if (j.contains("cost")) {
        const Json& cost = j.at("cost");
        Require(cost.is_number_integer(), "profile.number", ctx + " cost must be an integer");
        Require(cost.get<std::int64_t>() >= 0 || cost.is_number_unsigned(),
                "feature.cost",
                ctx + " has a negative cost");
        f.cost = static_cast<std::int32_t>(Int(cost, ctx + " cost", 0, kMaxCost));
    }
    if (j.contains("optional")) {
        f.optional = Bool(j.at("optional"), ctx + " optional");
    }
    return c;
}

struct Restriction {
    std::string id;
    std::vector<std::string> deny;
    std::vector<std::string> enable;
    std::optional<std::uint32_t> camera;
    std::optional<std::uint32_t> media;
    std::optional<std::uint32_t> capabilities;
    std::optional<std::int64_t> assist_max_ppm;
    Json limits = Json::object();
};

Restriction ReadRestriction(std::string_view text, const char* what) {
    const Json j = ParseStrict(text, what);
    Keys(j,
         {"schema",
          "id",
          "deny",
          "enable",
          "camera",
          "media",
          "capabilities",
          "assist_max_ppm",
          "limits"},
         {"schema", "id"},
         what);
    Require(Str(j.at("schema"), "schema") == kRestrictionSchema,
            "profile.schema",
            std::string(what) + " has an unsupported schema");
    Restriction r;
    r.id = Identifier(j.at("id"), std::string(what) + " id");
    if (j.contains("deny")) {
        r.deny = IdSet(j.at("deny"), std::string(what) + " deny", kMaxDocumentFeatures);
    }
    if (j.contains("enable")) {
        r.enable = IdSet(j.at("enable"), std::string(what) + " enable", kMaxDocumentFeatures);
    }
    if (j.contains("camera")) {
        r.camera = Flags(j.at("camera"), std::string(what) + " camera", kCameras);
    }
    if (j.contains("media")) {
        r.media = Flags(j.at("media"), std::string(what) + " media", kMedia);
    }
    if (j.contains("capabilities")) {
        r.capabilities =
            Flags(j.at("capabilities"), std::string(what) + " capabilities", kCapabilities);
    }
    if (j.contains("assist_max_ppm")) {
        r.assist_max_ppm =
            Int(j.at("assist_max_ppm"), std::string(what) + " assist_max_ppm", 0, 1'000'000);
    }
    if (j.contains("limits")) {
        Keys(j.at("limits"),
             {"modules",
              "queued_edges",
              "edges_per_command",
              "command_bytes",
              "state_bytes",
              "queries_per_tick"},
             {},
             std::string(what) + " limits");
        r.limits = j.at("limits");
    }
    return r;
}

std::uint32_t
Limit(const Json& limits, const char* key, std::uint32_t engine_max, std::int64_t lo) {
    if (!limits.contains(key)) {
        return engine_max;
    }
    return static_cast<std::uint32_t>(Int(
        limits.at(key), std::string("limits ") + key, lo, static_cast<std::int64_t>(engine_max)));
}

ProfileLimits ReadLimits(const Json& limits) {
    // Profiles may lower the engine budgets, never raise them.
    ProfileLimits out;
    out.modules = Limit(limits, "modules", static_cast<std::uint32_t>(kMaxProfileFeatures), 0);
    out.queued_edges =
        Limit(limits, "queued_edges", static_cast<std::uint32_t>(kMaxQueuedEdges), 1);
    out.edges_per_command =
        Limit(limits, "edges_per_command", static_cast<std::uint32_t>(kMaxNewEdgesPerCommand), 1);
    out.command_bytes =
        Limit(limits, "command_bytes", static_cast<std::uint32_t>(kMaxCommandBytes), 1);
    out.state_bytes = Limit(limits, "state_bytes", static_cast<std::uint32_t>(kMaxStateBytes), 1);
    out.queries_per_tick =
        Limit(limits, "queries_per_tick", static_cast<std::uint32_t>(kMaxFeatureQueries), 0);
    return out;
}

void NarrowLimit(std::uint32_t& current,
                 const Json& limits,
                 const char* key,
                 const std::string& who) {
    if (!limits.contains(key)) {
        return;
    }
    const std::int64_t value = Int(limits.at(key), who + " limits " + key, 0, UINT32_MAX);
    Require(value <= static_cast<std::int64_t>(current),
            "restriction.widen",
            who + " raises limit " + key);
    current = static_cast<std::uint32_t>(value);
}

// ---- canonical bytes ----------------------------------------------------------

class Writer {
public:
    void U8(std::uint32_t v) {
        bytes_.push_back(static_cast<std::uint8_t>(v));
    }
    void U16(std::uint32_t v) {
        U8(v & 0xFFu);
        U8((v >> 8) & 0xFFu);
    }
    void U32(std::uint32_t v) {
        U16(v & 0xFFFFu);
        U16(v >> 16);
    }
    void U64(std::uint64_t v) {
        U32(static_cast<std::uint32_t>(v));
        U32(static_cast<std::uint32_t>(v >> 32));
    }
    void I32(std::int32_t v) {
        U32(static_cast<std::uint32_t>(v));
    }
    void I64(std::int64_t v) {
        U64(static_cast<std::uint64_t>(v));
    }
    void Text(std::string_view s) {
        U16(static_cast<std::uint32_t>(s.size()));
        bytes_.insert(bytes_.end(), s.begin(), s.end());
    }
    void Texts(const std::vector<std::string>& list) {
        U16(static_cast<std::uint32_t>(list.size()));
        for (const std::string& s : list) {
            Text(s);
        }
    }
    [[nodiscard]] std::vector<std::uint8_t> Take() {
        return std::move(bytes_);
    }

private:
    std::vector<std::uint8_t> bytes_;
};

void WriteFeature(Writer& w, const ResolvedFeature& f) {
    w.Text(f.id);
    w.U16(f.module);
    w.U16(f.api_major);
    w.U16(f.api_minor);
    w.U16(f.state_schema);
    w.U16(f.state_bytes);
    w.U8(static_cast<std::uint32_t>(f.residency));
    w.U8(f.phase);
    w.U32(f.writes);
    w.U16(f.queries);
    w.U16(f.events);
    w.I32(f.cost);
    w.U8(f.optional ? 1 : 0);
    w.U64(f.verbs);
    w.U8(f.module_verbs ? 1 : 0);
    w.Texts(f.after);
    w.Texts(f.before);
    w.Texts(f.requires_features);
    w.Texts(f.excludes);
    w.Texts(f.services);
    w.Texts(f.provides);
    w.U16(static_cast<std::uint32_t>(f.roles.size()));
    for (const std::uint16_t r : f.roles) {
        w.U16(r);
    }
    w.U16(static_cast<std::uint32_t>(f.sockets.size()));
    for (const std::uint16_t s : f.sockets) {
        w.U16(s);
    }
    w.U32(f.capabilities);
    w.U16(static_cast<std::uint32_t>(f.params.size()));
    for (const ProfileParam& p : f.params) {
        w.Text(p.name);
        w.I64(p.value);
    }
}

std::vector<std::uint8_t> AuthorityBytes(const BodyProfile& p) {
    Writer w;
    w.Text(kProfileSchema);
    w.Text(p.id);
    w.U32(p.revision);
    w.U8(static_cast<std::uint32_t>(p.plan));
    w.Text(p.rig_authority);
    w.I32(p.physical.height_mm);
    w.I32(p.physical.radius_mm);
    w.I32(p.physical.step_mm);
    w.I64(p.physical.mass_g);
    w.U8(p.physical.media);
    w.U16(static_cast<std::uint32_t>(p.physical.materials.size()));
    for (const std::uint32_t m : p.physical.materials) {
        w.U32(m);
    }
    w.U32(p.capabilities);
    w.U8(p.policy.camera);
    w.I32(p.policy.assist_max_ppm);
    w.U32(p.limits.modules);
    w.U32(p.limits.queued_edges);
    w.U32(p.limits.edges_per_command);
    w.U32(p.limits.command_bytes);
    w.U32(p.limits.state_bytes);
    w.U32(p.limits.queries_per_tick);
    w.U64(p.verbs.core_handling_mask);
    w.U8(p.verbs.modules ? 1 : 0);
    std::uint32_t authority_features = 0;
    for (const ResolvedFeature& f : p.features) {
        authority_features += f.residency == FeatureResidency::Authority ? 1u : 0u;
    }
    w.U16(authority_features);
    for (const ResolvedFeature& f : p.features) {
        if (f.residency == FeatureResidency::Authority) {
            WriteFeature(w, f);
        }
    }
    // Non-default session caps close the record, so default-cap digests are
    // unchanged and peers with different caps disagree on the digest.
    if (p.caps != FeatureCaps{}) {
        w.U8('C');
        w.U16(p.caps.plugin_features);
        w.U16(p.caps.state_bytes);
        w.U16(p.caps.id_length);
        w.U16(p.caps.events);
    }
    return w.Take();
}

std::vector<std::uint8_t> VisualBytes(const BodyProfile& p) {
    Writer w;
    w.Text(kProfileSchema);
    w.Text(p.id);
    w.Texts(p.presentation.clips);
    w.Text(p.presentation.retarget);
    w.I32(p.presentation.comfort_gain_ppm);
    std::uint32_t cosmetic = 0;
    for (const ResolvedFeature& f : p.features) {
        cosmetic += f.residency == FeatureResidency::Cosmetic ? 1u : 0u;
    }
    w.U16(cosmetic);
    for (const ResolvedFeature& f : p.features) {
        if (f.residency == FeatureResidency::Cosmetic) {
            WriteFeature(w, f);
        }
    }
    return w.Take();
}

std::string Digest(const std::vector<std::uint8_t>& bytes) {
    return Sha256Hex(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

// ---- compile --------------------------------------------------------------------

std::int32_t Millimetres(std::int32_t micrometres) {
    return static_cast<std::int32_t>((static_cast<std::int64_t>(micrometres) + 500) / 1000);
}

// Installs the session caps for one compile and restores the defaults after.
class CapsScope {
public:
    explicit CapsScope(const FeatureCaps& caps) noexcept {
        SessionCaps() = caps;
    }
    ~CapsScope() {
        SessionCaps() = FeatureCaps{};
    }
    CapsScope(const CapsScope&) = delete;
    CapsScope& operator=(const CapsScope&) = delete;
    CapsScope(CapsScope&&) = delete;
    CapsScope& operator=(CapsScope&&) = delete;
};

BodyProfile CompileImpl(const ProfileInputs& in) {
    const std::string caps_problem = FeatureCapsProblem(in.caps);
    Require(caps_problem.empty(), "profile.caps", caps_problem);
    const CapsScope caps_scope(in.caps);
    Require(in.rig != nullptr, "profile.rig", "no rig was supplied");
    const RigGeometry& rig = *in.rig;
    Require(
        IsHexDigest(in.rig_authority), "profile.rig", "rig authority is not a lowercase sha256");
    Require(in.catalogue.size() <= kMaxProfileCatalogue, "profile.count", "catalogue is too large");

    // Every catalogue document is parsed strictly, referenced or not.
    std::map<std::string, Document> catalogue;
    for (const std::string_view text : in.catalogue) {
        Document doc = ReadProfileDocument(text, "base profile");
        const std::string id = doc.id;
        Require(catalogue.emplace(id, std::move(doc)).second,
                "profile.duplicate",
                "catalogue lists profile " + id + " twice");
    }
    const Document profile = ReadProfileDocument(in.profile, "profile");
    Require(
        profile.json.contains("revision"), "profile.field", "profile is missing field revision");

    // Base chain, nearest first, then reversed to root first.
    std::vector<const Document*> chain{&profile};
    std::set<std::string> visited{profile.id};
    for (const Document* at = &profile; !at->base.empty();) {
        Require(visited.insert(at->base).second,
                "profile.cycle",
                "base chain of " + profile.id + " revisits " + at->base);
        const auto it = catalogue.find(at->base);
        Require(it != catalogue.end(), "profile.base", "base profile " + at->base + " is missing");
        Require(chain.size() <= kMaxProfileBaseDepth, "profile.depth", "base chain is too deep");
        at = &it->second;
        chain.push_back(at);
    }
    std::reverse(chain.begin(), chain.end());

    // Built-in defaults: physical envelope from the rig, everything else open.
    Layered state;
    state.physical["height_mm"] = Millimetres(rig.envelope.height);
    state.physical["radius_mm"] = Millimetres(rig.envelope.radius);
    state.physical["step_mm"] = Millimetres(rig.envelope.stepHeight);
    state.physical["media"] = Json::array({"ground"});
    state.physical["materials"] = Json::array();
    for (const Document* doc : chain) {
        ApplyLayer(state, *doc);
    }

    BodyProfile out;
    out.caps = in.caps;
    out.id = profile.id;
    out.revision = static_cast<std::uint32_t>(
        Int(profile.json.at("revision"), "profile revision", 1, UINT32_MAX));
    for (const Document* doc : chain) {
        out.lineage.push_back(doc->id);
    }

    // Rig pin.
    Keys(state.rig, {"plan", "authority"}, {"plan", "authority"}, "rig");
    {
        const std::string plan = Str(state.rig.at("plan"), "rig plan");
        const auto it = std::find_if(
            kPlans.begin(), kPlans.end(), [&](const auto& entry) { return entry.first == plan; });
        Require(it != kPlans.end(), "profile.field", "rig plan is unknown");
        out.plan = it->second;
        Require(out.plan == rig.plan, "rig.plan", "profile plan does not match the rig");
        out.rig_authority = Str(state.rig.at("authority"), "rig authority");
        Require(IsHexDigest(out.rig_authority) && out.rig_authority == in.rig_authority,
                "rig.pin",
                "profile is pinned to a different rig authority");
    }

    // Physical policy.
    {
        const Json& ph = state.physical;
        Keys(ph,
             {"height_mm", "radius_mm", "step_mm", "mass_g", "media", "materials"},
             {"height_mm", "radius_mm", "step_mm", "mass_g", "media", "materials"},
             "physical");
        out.physical.height_mm =
            static_cast<std::int32_t>(Int(ph.at("height_mm"), "physical height_mm", 1, 100'000));
        out.physical.radius_mm = static_cast<std::int32_t>(
            Int(ph.at("radius_mm"), "physical radius_mm", 1, out.physical.height_mm));
        out.physical.step_mm = static_cast<std::int32_t>(
            Int(ph.at("step_mm"), "physical step_mm", 0, out.physical.height_mm));
        out.physical.mass_g = Int(ph.at("mass_g"), "physical mass_g", 1, 1'000'000'000);
        out.physical.media =
            static_cast<std::uint8_t>(Flags(ph.at("media"), "physical media", kMedia));
        Require(out.physical.media != 0, "profile.field", "physical media is empty");
        const Json& materials = ph.at("materials");
        Require(materials.is_array() && materials.size() <= kMaxMaterials,
                "profile.field",
                "physical materials must be a short array");
        for (const Json& m : materials) {
            out.physical.materials.push_back(
                static_cast<std::uint32_t>(Int(m, "physical material", 0, UINT32_MAX)));
        }
        std::vector<std::uint32_t> sorted = out.physical.materials;
        std::sort(sorted.begin(), sorted.end());
        Require(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end(),
                "profile.duplicate",
                "physical materials repeat an entry");
    }

    // Requested capabilities must be granted by the rig.
    std::uint32_t requested = rig.capabilities;
    if (state.capabilities.has_value()) {
        requested = Flags(*state.capabilities, "capabilities", kCapabilities);
        Require((requested & ~rig.capabilities) == 0,
                "rig.capability",
                "profile requests a capability the rig does not grant");
    }
    out.capabilities = requested & rig.capabilities;

    // Policy, limits and presentation.
    Keys(state.policy, {"camera", "assist_max_ppm"}, {}, "policy");
    if (state.policy.contains("camera")) {
        out.policy.camera =
            static_cast<std::uint8_t>(Flags(state.policy.at("camera"), "policy camera", kCameras));
    }
    if (state.policy.contains("assist_max_ppm")) {
        out.policy.assist_max_ppm = static_cast<std::int32_t>(
            Int(state.policy.at("assist_max_ppm"), "policy assist_max_ppm", 0, 1'000'000));
    }
    out.limits = ReadLimits(state.limits);
    Keys(state.presentation, {"clips", "retarget", "comfort_gain_ppm"}, {}, "presentation");
    if (state.presentation.contains("clips")) {
        const Json& clips = state.presentation.at("clips");
        Require(clips.is_array() && clips.size() <= kMaxClips,
                "profile.field",
                "presentation clips must be a short array");
        for (const Json& clip : clips) {
            out.presentation.clips.push_back(Str(clip, "presentation clip"));
        }
    }
    if (state.presentation.contains("retarget")) {
        out.presentation.retarget = Str(state.presentation.at("retarget"), "presentation retarget");
    }
    if (state.presentation.contains("comfort_gain_ppm")) {
        out.presentation.comfort_gain_ppm =
            static_cast<std::int32_t>(Int(state.presentation.at("comfort_gain_ppm"),
                                          "presentation comfort_gain_ppm",
                                          0,
                                          2'000'000));
    }

    // Features declared by the inheritance layers.
    std::map<std::string, Candidate> candidates;
    for (const auto& [id, json] : state.features) {
        candidates.emplace(id, ReadFeature(id, json));
    }
    std::map<std::string, ProfileDiagnostic> disabled;
    for (const auto& [id, layer] : state.removed) {
        disabled[id] = {"feature.disabled", id, "disabled by " + layer};
    }

    // Restriction layers: game mode, then server. Each only narrows.
    std::set<std::string> denied;
    const std::pair<std::string_view, const char*> restriction_layers[] = {
        {in.mode, "mode restriction"}, {in.server, "server restriction"}};
    for (const auto& [text, what] : restriction_layers) {
        if (text.empty()) {
            continue;
        }
        const Restriction r = ReadRestriction(text, what);
        const std::string who = std::string(what) + " " + r.id;
        for (const std::string& id : r.enable) {
            Require(candidates.count(id) != 0 && denied.count(id) == 0,
                    "restriction.widen",
                    who + " enables feature " + id + " that earlier layers did not permit");
        }
        for (const std::string& id : r.deny) {
            if (candidates.count(id) != 0 && denied.insert(id).second) {
                disabled[id] = {"feature.denied", id, "denied by " + who};
            }
        }
        if (r.camera.has_value()) {
            Require((*r.camera & ~static_cast<std::uint32_t>(out.policy.camera)) == 0,
                    "restriction.widen",
                    who + " adds a camera mode");
            out.policy.camera = static_cast<std::uint8_t>(*r.camera);
        }
        if (r.media.has_value()) {
            Require((*r.media & ~static_cast<std::uint32_t>(out.physical.media)) == 0,
                    "restriction.widen",
                    who + " adds a medium");
            Require(*r.media != 0, "profile.field", who + " leaves no medium");
            out.physical.media = static_cast<std::uint8_t>(*r.media);
        }
        if (r.capabilities.has_value()) {
            Require((*r.capabilities & ~out.capabilities) == 0,
                    "restriction.widen",
                    who + " adds a capability");
            out.capabilities = *r.capabilities;
        }
        if (r.assist_max_ppm.has_value()) {
            Require(*r.assist_max_ppm <= out.policy.assist_max_ppm,
                    "restriction.widen",
                    who + " raises assist_max_ppm");
            out.policy.assist_max_ppm = static_cast<std::int32_t>(*r.assist_max_ppm);
        }
        NarrowLimit(out.limits.modules, r.limits, "modules", who);
        NarrowLimit(out.limits.queued_edges, r.limits, "queued_edges", who);
        NarrowLimit(out.limits.edges_per_command, r.limits, "edges_per_command", who);
        NarrowLimit(out.limits.command_bytes, r.limits, "command_bytes", who);
        NarrowLimit(out.limits.state_bytes, r.limits, "state_bytes", who);
        NarrowLimit(out.limits.queries_per_tick, r.limits, "queries_per_tick", who);
        Require(out.limits.queued_edges >= 1 && out.limits.edges_per_command >= 1 &&
                    out.limits.command_bytes >= 1 && out.limits.state_bytes >= 1,
                "profile.limit",
                who + " leaves a zero ledger budget");
    }

    // Bind rig names to indices.
    for (auto& [id, c] : candidates) {
        (void)id;
        for (const std::string& name : c.role_names) {
            const auto it = std::find_if(rig.roles.begin(),
                                         rig.roles.end(),
                                         [&](const RigRole& role) { return role.id == name; });
            if (it != rig.roles.end()) {
                c.feature.roles.push_back(static_cast<std::uint16_t>(it - rig.roles.begin()));
            }
        }
        for (const std::string& name : c.socket_names) {
            const auto it =
                std::find_if(rig.sockets.begin(), rig.sockets.end(), [&](const RigSocket& socket) {
                    return socket.id == name;
                });
            if (it != rig.sockets.end()) {
                c.feature.sockets.push_back(static_cast<std::uint16_t>(it - rig.sockets.begin()));
            }
        }
        std::sort(c.feature.roles.begin(), c.feature.roles.end());
        std::sort(c.feature.sockets.begin(), c.feature.sockets.end());
    }

    // Requirement resolution to a fixed point. A feature that loses a requirement
    // is disabled when optional and refuses the profile when mandatory.
    std::set<std::string> enabled;
    for (const auto& [id, c] : candidates) {
        (void)c;
        enabled.insert(id);
    }
    const auto lose = [&](const std::string& id, const char* rule, const std::string& detail) {
        const Candidate& c = candidates.at(id);
        Require(c.feature.optional, rule, "mandatory feature " + id + " " + detail);
        enabled.erase(id);
        disabled[id] = {rule, id, detail};
    };
    for (const std::string& id : denied) {
        lose(id, "feature.denied", disabled.at(id).detail);
    }
    const std::set<std::string> host_services(in.host_services.begin(), in.host_services.end());
    for (bool changed = true; changed;) {
        changed = false;
        std::map<std::string, std::string> providers;
        for (const std::string& id : enabled) {
            for (const std::string& service : candidates.at(id).feature.provides) {
                const bool inserted = providers.emplace(service, id).second;
                Require(inserted && host_services.count(service) == 0,
                        "feature.provides",
                        "service " + service + " has more than one provider");
            }
        }
        for (const std::string& id : std::vector<std::string>(enabled.begin(), enabled.end())) {
            const Candidate& c = candidates.at(id);
            const ResolvedFeature& f = c.feature;
            std::string missing;
            const char* rule = nullptr;
            if (f.roles.size() != c.role_names.size()) {
                rule = "rig.role";
                missing = "needs a rig role the rig does not define";
            } else if (f.sockets.size() != c.socket_names.size()) {
                rule = "rig.socket";
                missing = "needs a rig socket the rig does not define";
            } else if ((f.capabilities & ~out.capabilities) != 0) {
                rule = "feature.capability";
                missing = "needs a capability that is not available";
            } else {
                for (const std::string& dep : f.requires_features) {
                    if (enabled.count(dep) == 0) {
                        rule = "feature.requires";
                        missing = "requires feature " + dep + " which is not enabled";
                        break;
                    }
                }
                for (const std::string& service : f.services) {
                    if (rule == nullptr && host_services.count(service) == 0 &&
                        providers.count(service) == 0) {
                        rule = "feature.service";
                        missing = "requires service " + service + " which nothing provides";
                    }
                }
            }
            if (rule != nullptr) {
                lose(id, rule, missing);
                changed = true;
            }
        }
    }

    // Final admission over the enabled set.
    std::set<std::uint16_t> modules;
    std::uint32_t state_total = 0;
    std::uint32_t query_total = 0;
    out.verbs.queued_edges = out.limits.queued_edges;
    out.verbs.core_handling_mask = 0;
    out.verbs.modules = false;
    for (const std::string& id : enabled) {
        const ResolvedFeature& f = candidates.at(id).feature;
        Require(modules.insert(f.module).second,
                "feature.module",
                "feature " + id + " reuses ledger module " + std::to_string(f.module));
        for (const std::string& other : f.excludes) {
            Require(enabled.count(other) == 0,
                    "feature.excludes",
                    "feature " + id + " excludes enabled feature " + other);
        }
        state_total += f.state_bytes;
        query_total += f.queries;
        out.verbs.core_handling_mask |= f.verbs;
        out.verbs.modules = out.verbs.modules || f.module_verbs;
        out.features.push_back(f);
    }
    Require(out.features.size() <= out.limits.modules,
            "profile.count",
            "profile enables more features than its module limit");
    Require(state_total <= out.limits.state_bytes,
            "profile.state",
            "enabled features exceed the owner state budget");
    Require(query_total <= out.limits.queries_per_tick,
            "profile.queries",
            "enabled features exceed the per-tick query budget");
    for (const auto& [id, diagnostic] : disabled) {
        out.disabled.push_back(id);
        out.diagnostics.push_back(diagnostic);
    }

    out.authority_bytes = AuthorityBytes(out);
    out.authority_sha256 = Digest(out.authority_bytes);
    out.visual_bytes = VisualBytes(out);
    out.visual_sha256 = Digest(out.visual_bytes);
    return out;
}

} // namespace

std::string FeatureCapsProblem(const FeatureCaps& caps) {
    const struct {
        const char* name;
        std::uint16_t value;
        std::uint16_t ceiling;
    } checks[] = {
        {"plugin_features", caps.plugin_features, kPluginFeaturesCeiling},
        {"state_bytes", caps.state_bytes, kFeatureStateBytesCeiling},
        {"id_length", caps.id_length, kFeatureIdLengthCeiling},
        {"events", caps.events, kFeatureEventsCeiling},
    };
    for (const auto& check : checks) {
        if (check.value == 0 || check.value > check.ceiling) {
            return std::string("session feature cap ") + check.name + " is " +
                   std::to_string(check.value) + "; it must be 1.." + std::to_string(check.ceiling);
        }
    }
    return {};
}

const ResolvedFeature* BodyProfile::find(std::string_view feature_id) const noexcept {
    const auto it =
        std::lower_bound(features.begin(),
                         features.end(),
                         feature_id,
                         [](const ResolvedFeature& f, std::string_view id) { return f.id < id; });
    return it != features.end() && it->id == feature_id ? &*it : nullptr;
}

bool CompileBodyProfile(const ProfileInputs& inputs,
                        std::shared_ptr<const BodyProfile>& out,
                        ProfileError& error) {
    try {
        auto compiled = std::make_shared<const BodyProfile>(CompileImpl(inputs));
        out = std::move(compiled);
        return true;
    } catch (const Refusal& r) {
        error = {r.rule, r.message};
        return false;
    } catch (const std::bad_alloc&) {
        error = {"profile.memory", "profile compile ran out of memory"};
        return false;
    }
}

} // namespace luminumbra::body
