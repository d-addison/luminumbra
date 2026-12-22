#include "EcotopeGraph.h"

#include "../authoring/KitJson.h"
#include "../core/JsonCompare.h"
#include "../props/PropCodec.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace Luminumbra::World {
namespace {
using Authoring::KitJson::Fields;
using Authoring::KitJson::FieldsOptional;
using Authoring::KitJson::Id;
using Authoring::KitJson::Identifier;
using Authoring::KitJson::Json;
using Authoring::KitJson::Names;
using Authoring::KitJson::Parse;
using Authoring::KitJson::Require;
using Kind = EcotopeGraphNodeKind;

constexpr std::string_view kGraphSchema = "luminumbra.ecotope_graph.v1";
constexpr std::string_view kIrSchema = "luminumbra.ecotope.v1";
constexpr std::size_t kMaxCommentTextBytes = 2048;

double FiniteNumber(const Json& value, const char* label) {
    Require(value.is_number(), std::string(label) + " must be a number");
    const double number = value.get<double>();
    Require(std::isfinite(number), std::string(label) + " must be finite");
    return number;
}

int IntegerInRange(const Json& value, int low, int high, const char* label) {
    Require(value.is_number_integer(), std::string(label) + " must be an integer");
    const auto parsed = value.get<std::int64_t>();
    Require(parsed >= low && parsed <= high, std::string(label) + " out of range");
    return static_cast<int>(parsed);
}

std::string_view KindName(Kind kind) {
    switch (kind) {
        case Kind::Pool:
            return "pool";
        case Kind::Density:
            return "density";
        case Kind::Requires:
            return "requires";
        case Kind::Excludes:
            return "excludes";
        case Kind::Falloff:
            return "falloff";
        case Kind::CultureFilter:
            return "culture_filter";
        case Kind::PassOrder:
            return "pass_order";
        case Kind::FieldWrite:
            return "field_write";
        case Kind::RuleOutput:
            return "rule_output";
    }
    throw std::invalid_argument("unknown ecotope graph node kind");
}

Kind ParseKind(const std::string& name) {
    if (name == "pool") {
        return Kind::Pool;
    }
    if (name == "density") {
        return Kind::Density;
    }
    if (name == "requires") {
        return Kind::Requires;
    }
    if (name == "excludes") {
        return Kind::Excludes;
    }
    if (name == "falloff") {
        return Kind::Falloff;
    }
    if (name == "culture_filter") {
        return Kind::CultureFilter;
    }
    if (name == "pass_order") {
        return Kind::PassOrder;
    }
    if (name == "field_write") {
        return Kind::FieldWrite;
    }
    if (name == "rule_output") {
        return Kind::RuleOutput;
    }
    throw std::invalid_argument("unknown ecotope graph node type " + name);
}

EcotopeGraphLayout ParseLayout(const Json& object) {
    Require(object.is_object(), "ecotope graph layout must be an object");
    for (const auto& entry : object.items()) {
        Require(entry.key() == "nodes" || entry.key() == "comments",
                "unexpected ecotope graph layout field " + entry.key());
    }
    EcotopeGraphLayout result;
    if (object.contains("nodes")) {
        const auto& nodeMap = object.at("nodes");
        Require(nodeMap.is_object() && nodeMap.size() <= EcotopeGraph::maxNodes,
                "invalid ecotope graph layout nodes");
        for (const auto& [nodeId, entry] : nodeMap.items()) {
            Require(Identifier(nodeId), "invalid layout node id " + nodeId);
            Fields(entry, {"x", "y", "collapsed"});
            Require(entry.at("collapsed").is_boolean(), "layout collapsed must be a boolean");
            result.nodes.emplace(nodeId,
                                 EcotopeNodeLayout{FiniteNumber(entry.at("x"), "layout x"),
                                                   FiniteNumber(entry.at("y"), "layout y"),
                                                   entry.at("collapsed").get<bool>()});
        }
    }
    if (object.contains("comments")) {
        const auto& comments = object.at("comments");
        Require(comments.is_array() && comments.size() <= EcotopeGraph::maxComments,
                "invalid ecotope graph layout comments");
        Names commentIds;
        for (const auto& entry : comments) {
            Fields(entry, {"id", "text", "x", "y", "width", "height"});
            EcotopeGraphComment comment;
            comment.id = Id(entry, "id");
            Require(commentIds.insert(comment.id).second, "duplicate comment id " + comment.id);
            Require(entry.at("text").is_string(), "comment text must be a string");
            comment.text = entry.at("text").get<std::string>();
            Require(comment.text.size() <= kMaxCommentTextBytes, "comment text exceeds limit");
            comment.x = FiniteNumber(entry.at("x"), "comment x");
            comment.y = FiniteNumber(entry.at("y"), "comment y");
            comment.width = FiniteNumber(entry.at("width"), "comment width");
            comment.height = FiniteNumber(entry.at("height"), "comment height");
            Require(comment.width >= 0.0 && comment.height >= 0.0,
                    "comment dimensions must be non-negative");
            result.comments.push_back(std::move(comment));
        }
    }
    return result;
}

Json SerializeLayout(const EcotopeGraphLayout& layout) {
    Json result = Json::object();
    if (!layout.nodes.empty()) {
        Json nodeMap = Json::object();
        for (const auto& [nodeId, info] : layout.nodes) {
            nodeMap[nodeId] = {
                {"collapsed", info.collapsed},
                {"x", info.x},
                {"y", info.y},
            };
        }
        result["nodes"] = std::move(nodeMap);
    }
    if (!layout.comments.empty()) {
        Json comments = Json::array();
        for (const auto& comment : layout.comments) {
            comments.push_back({
                {"height", comment.height},
                {"id", comment.id},
                {"text", comment.text},
                {"width", comment.width},
                {"x", comment.x},
                {"y", comment.y},
            });
        }
        result["comments"] = std::move(comments);
    }
    return result;
}

void ParsePredicateParams(const Json& params, EcotopeGraphNode& node) {
    // Allow halo pool radii above 32 and pool targets on falloff here so the
    // exact IR admission messages surface when EcotopeRules::Compile runs.
    if (params.contains("field")) {
        Fields(params, {"field", "radius_m"});
        Require(params.at("field").is_string(), "predicate field must be a string");
        node.field = params.at("field").get<std::string>();
    } else {
        Fields(params, {"pool", "radius_m"});
        node.pool = Id(params, "pool");
    }
    node.radiusM = IntegerInRange(params.at("radius_m"), -1000000000, 1000000000, "radius_m");
}

EcotopeGraphNode ParseNode(const Json& entry) {
    Fields(entry, {"id", "type", "params"});
    EcotopeGraphNode node;
    node.id = Id(entry, "id");
    Require(entry.at("type").is_string(), "node type must be a string");
    node.kind = ParseKind(entry.at("type").get<std::string>());
    const auto& params = entry.at("params");
    Require(params.is_object(), "node params must be an object");
    switch (node.kind) {
        case Kind::Pool:
            Fields(params, {"pool"});
            node.pool = Id(params, "pool");
            break;
        case Kind::Density:
            Fields(params, {"value", "attempts"});
            node.density = FiniteNumber(params.at("value"), "density");
            node.attempts =
                IntegerInRange(params.at("attempts"), -1000000000, 1000000000, "attempts");
            break;
        case Kind::Requires:
        case Kind::Excludes:
        case Kind::Falloff:
            ParsePredicateParams(params, node);
            break;
        case Kind::CultureFilter:
            Fields(params, {"cultures"});
            Require(params.at("cultures").is_array(), "cultures must be an array");
            for (const auto& item : params.at("cultures")) {
                Require(item.is_string(), "culture must be a string");
                node.cultures.push_back(item.get<std::string>());
            }
            break;
        case Kind::PassOrder:
            FieldsOptional(params, {"pass"}, {"at"});
            node.pass = IntegerInRange(params.at("pass"), -1000000000, 1000000000, "pass");
            if (params.contains("at")) {
                const auto& coords = params.at("at");
                Require(coords.is_array() && coords.size() == 2,
                        "authored sites need an integer XZ pair");
                node.at = std::array<int, 2>{
                    IntegerInRange(coords.at(0), -1000000000, 1000000000, "authored coordinate"),
                    IntegerInRange(coords.at(1), -1000000000, 1000000000, "authored coordinate")};
            }
            break;
        case Kind::FieldWrite:
            Fields(params, {"fields"});
            Require(params.at("fields").is_array(), "fields must be an array");
            for (const auto& item : params.at("fields")) {
                Require(item.is_string(), "field write must be a string");
                node.fields.push_back(item.get<std::string>());
            }
            break;
        case Kind::RuleOutput:
            Fields(params, {"ecotope", "index"});
            node.ecotope = Id(params, "ecotope");
            node.index = IntegerInRange(params.at("index"), 0, 63, "rule index");
            break;
    }
    return node;
}

Json SerializeDensityValue(double value) {
    if (std::isfinite(value) && (value == 0.0 || value == 1.0)) {
        return static_cast<unsigned>(value);
    }
    return value;
}

Json SerializePredicateParams(const EcotopeGraphNode& node) {
    if (!node.field.empty()) {
        return {{"field", node.field}, {"radius_m", node.radiusM}};
    }
    return {{"pool", node.pool}, {"radius_m", node.radiusM}};
}

Json SerializeNode(const EcotopeGraphNode& node) {
    Json params = Json::object();
    switch (node.kind) {
        case Kind::Pool:
            params["pool"] = node.pool;
            break;
        case Kind::Density:
            params["value"] = SerializeDensityValue(node.density);
            params["attempts"] = node.attempts;
            break;
        case Kind::Requires:
        case Kind::Excludes:
        case Kind::Falloff:
            params = SerializePredicateParams(node);
            break;
        case Kind::CultureFilter:
            params["cultures"] = node.cultures;
            break;
        case Kind::PassOrder:
            params["pass"] = node.pass;
            if (node.at.has_value()) {
                params["at"] = Json::array({node.at.value()[0], node.at.value()[1]});
            }
            break;
        case Kind::FieldWrite:
            params["fields"] = node.fields;
            break;
        case Kind::RuleOutput:
            params["ecotope"] = node.ecotope;
            params["index"] = node.index;
            break;
    }
    return {
        {"id", node.id},
        {"params", std::move(params)},
        {"type", KindName(node.kind)},
    };
}

std::string FormatCycle(const std::vector<EcotopeGraphNode>& nodes,
                        const std::vector<std::size_t>& path,
                        std::size_t target) {
    const auto start = std::find(path.begin(), path.end(), target);
    std::string text = "ecotope graph contains a cycle: ";
    for (auto it = start; it != path.end(); ++it) {
        text += nodes.at(*it).id;
        text += " -> ";
    }
    text += nodes.at(target).id;
    return text;
}

void DetectCycles(const std::vector<EcotopeGraphNode>& nodes,
                  const std::vector<std::vector<std::size_t>>& adjacency) {
    // Iterative 3-color DFS avoids deep recursion on large authored graphs.
    std::vector<std::uint8_t> color(nodes.size(), 0);
    std::vector<std::size_t> path;
    std::vector<std::size_t> nextEdge(nodes.size(), 0);
    for (std::size_t root = 0; root < nodes.size(); ++root) {
        if (color.at(root) != 0) {
            continue;
        }
        color.at(root) = 1;
        path.push_back(root);
        while (!path.empty()) {
            const std::size_t current = path.back();
            auto& edgePos = nextEdge.at(current);
            const auto& outgoing = adjacency.at(current);
            if (edgePos == outgoing.size()) {
                color.at(current) = 2;
                path.pop_back();
                continue;
            }
            const std::size_t neighbor = outgoing.at(edgePos++);
            if (color.at(neighbor) == 1) {
                throw std::invalid_argument(FormatCycle(nodes, path, neighbor));
            }
            if (color.at(neighbor) == 0) {
                color.at(neighbor) = 1;
                path.push_back(neighbor);
            }
        }
    }
}

void ValidatePortCompatibility(const EcotopeGraphNode& source,
                               const EcotopeGraphNode& target,
                               const EcotopeGraphEdge& edge) {
    const auto& fp = edge.fromPort;
    const auto& tp = edge.toPort;
    if (fp == "order" && tp == "after") {
        Require(source.kind == Kind::RuleOutput || source.kind == Kind::PassOrder,
                "order output requires rule_output or pass_order node " + source.id);
        Require(target.kind == Kind::RuleOutput || target.kind == Kind::PassOrder,
                "after input requires rule_output or pass_order node " + target.id);
        return;
    }
    Require(target.kind == Kind::RuleOutput,
            "data input port " + tp + " requires rule_output node " + target.id);
    if (tp == "pool") {
        Require(source.kind == Kind::Pool && fp == "pool",
                "rule_output " + target.id + " pool input requires pool node output");
        return;
    }
    if (tp == "density") {
        Require(source.kind == Kind::Density && fp == "density",
                "rule_output " + target.id + " density input requires density node output");
        return;
    }
    if (tp == "pass") {
        Require(source.kind == Kind::PassOrder && fp == "pass",
                "rule_output " + target.id + " pass input requires pass_order node output");
        return;
    }
    if (tp == "cultures") {
        Require(source.kind == Kind::CultureFilter && fp == "cultures",
                "rule_output " + target.id + " cultures input requires culture_filter output");
        return;
    }
    if (tp == "writes") {
        Require(source.kind == Kind::FieldWrite && fp == "writes",
                "rule_output " + target.id + " writes input requires field_write output");
        return;
    }
    if (tp == "requires") {
        Require(source.kind == Kind::Requires && fp == "predicate",
                "rule_output " + target.id + " requires input requires requires node output");
        return;
    }
    if (tp == "excludes") {
        Require(source.kind == Kind::Excludes && fp == "predicate",
                "rule_output " + target.id + " excludes input requires excludes node output");
        return;
    }
    if (tp == "falloff") {
        Require(source.kind == Kind::Falloff && fp == "falloff",
                "rule_output " + target.id + " falloff input requires falloff node output");
        return;
    }
    throw std::invalid_argument("unknown ecotope graph port connection " + fp + " -> " + tp);
}

struct RuleWiring {
    const EcotopeGraphNode* output = nullptr;
    const EcotopeGraphNode* pool = nullptr;
    const EcotopeGraphNode* density = nullptr;
    const EcotopeGraphNode* pass = nullptr;
    const EcotopeGraphNode* cultures = nullptr;
    const EcotopeGraphNode* writes = nullptr;
    std::vector<const EcotopeGraphNode*> requiredPredicates;
    std::vector<const EcotopeGraphNode*> excludedPredicates;
    std::vector<const EcotopeGraphNode*> falloffPredicates;
};

void AttachSingleInput(const EcotopeGraphNode*& slot,
                       const EcotopeGraphNode& source,
                       const EcotopeGraphNode& target,
                       const std::string& port) {
    Require(slot == nullptr,
            "rule_output " + target.id + " accepts only one input on port " + port);
    slot = &source;
}

Json BuildRuleJson(const RuleWiring& wiring) {
    Require(wiring.output != nullptr, "missing rule_output node");
    const std::string& id = wiring.output->id;
    Require(wiring.pool != nullptr, "rule_output " + id + " missing required input pool");
    Require(wiring.density != nullptr, "rule_output " + id + " missing required input density");
    Require(wiring.pass != nullptr, "rule_output " + id + " missing required input pass");
    Json rule = Json::object();
    rule["pass"] = wiring.pass->pass;
    if (wiring.pass->at.has_value()) {
        const auto& coords = wiring.pass->at.value();
        rule["at"] = Json::array({coords[0], coords[1]});
    }
    rule["pool"] = wiring.pool->pool;
    rule["attempts"] = wiring.density->attempts;
    rule["density"] = SerializeDensityValue(wiring.density->density);
    Json reqList = Json::array();
    for (const auto* node : wiring.requiredPredicates) {
        reqList.push_back(SerializePredicateParams(*node));
    }
    Json excList = Json::array();
    for (const auto* node : wiring.excludedPredicates) {
        excList.push_back(SerializePredicateParams(*node));
    }
    Json fallList = Json::array();
    for (const auto* node : wiring.falloffPredicates) {
        fallList.push_back(SerializePredicateParams(*node));
    }
    rule["requires"] = std::move(reqList);
    rule["excludes"] = std::move(excList);
    rule["falloff"] = std::move(fallList);
    rule["writes"] = wiring.writes != nullptr ? Json(wiring.writes->fields) : Json::array();
    return rule;
}

void ValidateGraphHeader(const EcotopeGraph& graph) {
    Require(Identifier(graph.id), "invalid id");
    Require(Identifier(graph.kitId), "invalid kit_id");
    Require(graph.tier == "sim_data" || graph.tier == "client_cosmetic", "invalid ecotope tier");
    Require(!graph.ecotopes.empty() && graph.ecotopes.size() <= 64, "expected ecotopes");
    Require(!graph.nodes.empty() && graph.nodes.size() <= EcotopeGraph::maxNodes,
            "invalid ecotope graph node count");
    Require(graph.edges.size() <= EcotopeGraph::maxEdges, "too many ecotope graph edges");
}

std::string AppendPredicateNode(EcotopeGraph& graph,
                                const std::string& prefix,
                                Kind kind,
                                const Json& predicate,
                                const std::string& outNodeId,
                                const char* toPort) {
    EcotopeGraphNode node;
    node.id = prefix;
    node.kind = kind;
    ParsePredicateParams(predicate, node);
    const char* fromPort = kind == Kind::Falloff ? "falloff" : "predicate";
    graph.nodes.push_back(node);
    graph.edges.push_back({node.id, fromPort, outNodeId, toPort});
    return node.id;
}

void LiftEcotopeRule(EcotopeGraph& graph,
                     std::size_t ecoIdx,
                     const std::string& ecotopeId,
                     const std::string& cultureNodeId,
                     std::size_t ruleIdx,
                     const Json& spec) {
    FieldsOptional(
        spec,
        {"pass", "pool", "attempts", "density", "requires", "excludes", "falloff", "writes"},
        {"at"});
    const std::string prefix = "e" + std::to_string(ecoIdx) + "_r" + std::to_string(ruleIdx);
    const std::string outId = prefix + "_out";

    EcotopeGraphNode poolNode;
    poolNode.id = prefix + "_pool";
    poolNode.kind = Kind::Pool;
    poolNode.pool = Id(spec, "pool");
    graph.nodes.push_back(poolNode);
    graph.edges.push_back({poolNode.id, "pool", outId, "pool"});

    EcotopeGraphNode densityNode;
    densityNode.id = prefix + "_density";
    densityNode.kind = Kind::Density;
    densityNode.density = FiniteNumber(spec.at("density"), "density");
    Require(spec.at("attempts").is_number_integer(), "attempts must be an integer");
    densityNode.attempts = spec.at("attempts").get<int>();
    graph.nodes.push_back(densityNode);
    graph.edges.push_back({densityNode.id, "density", outId, "density"});

    EcotopeGraphNode passNode;
    passNode.id = prefix + "_pass";
    passNode.kind = Kind::PassOrder;
    Require(spec.at("pass").is_number_integer(), "pass must be an integer");
    passNode.pass = spec.at("pass").get<int>();
    if (spec.contains("at")) {
        const auto& coords = spec.at("at");
        Require(coords.is_array() && coords.size() == 2 && coords.at(0).is_number_integer() &&
                    coords.at(1).is_number_integer(),
                "authored sites need an integer XZ pair");
        passNode.at = std::array<int, 2>{coords.at(0).get<int>(), coords.at(1).get<int>()};
    }
    graph.nodes.push_back(passNode);
    graph.edges.push_back({passNode.id, "pass", outId, "pass"});

    if (!cultureNodeId.empty()) {
        graph.edges.push_back({cultureNodeId, "cultures", outId, "cultures"});
    }

    const auto liftList = [&](const char* key, Kind kind, const char* shortName) {
        const auto& list = spec.at(key);
        Require(list.is_array() && list.size() <= 8, "invalid ecotope condition list");
        for (std::size_t i = 0; i < list.size(); ++i) {
            const std::string predId = prefix + "_" + shortName + "_" + std::to_string(i);
            AppendPredicateNode(graph, predId, kind, list.at(i), outId, key);
        }
    };
    liftList("requires", Kind::Requires, "req");
    liftList("excludes", Kind::Excludes, "exc");
    liftList("falloff", Kind::Falloff, "fall");

    const auto& writes = spec.at("writes");
    Require(writes.is_array(), "invalid field writes");
    if (!writes.empty()) {
        EcotopeGraphNode writeNode;
        writeNode.id = prefix + "_writes";
        writeNode.kind = Kind::FieldWrite;
        for (const auto& item : writes) {
            Require(item.is_string(), "field write must be a string");
            writeNode.fields.push_back(item.get<std::string>());
        }
        graph.nodes.push_back(writeNode);
        graph.edges.push_back({writeNode.id, "writes", outId, "writes"});
    }

    EcotopeGraphNode outNode;
    outNode.id = outId;
    outNode.kind = Kind::RuleOutput;
    outNode.ecotope = ecotopeId;
    outNode.index = static_cast<int>(ruleIdx);
    graph.nodes.push_back(outNode);
}

std::map<std::string, std::size_t> IndexNodes(const std::vector<EcotopeGraphNode>& nodes) {
    std::map<std::string, std::size_t> byId;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto& node = nodes.at(i);
        Require(Identifier(node.id), "invalid node id " + node.id);
        Require(byId.emplace(node.id, i).second, "duplicate ecotope graph node " + node.id);
    }
    return byId;
}

std::map<std::string, std::size_t> IndexEcotopes(const std::vector<EcotopeGraphEcotope>& ecotopes) {
    std::map<std::string, std::size_t> byId;
    for (std::size_t i = 0; i < ecotopes.size(); ++i) {
        const auto& eco = ecotopes.at(i);
        Require(Identifier(eco.id), "invalid ecotope id " + eco.id);
        Require(Identifier(eco.biome), "invalid biome");
        Require(eco.channel >= 0 && eco.channel <= 7, "invalid ecotope channel");
        Require(byId.emplace(eco.id, i).second, "duplicate ecotope " + eco.id);
    }
    return byId;
}

void WireEdge(const EcotopeGraphEdge& edge,
              const EcotopeGraphNode& source,
              const EcotopeGraphNode& target,
              std::map<std::string, RuleWiring>& wirings) {
    if (edge.toPort == "after") {
        return;
    }
    auto& wiring = wirings[target.id];
    if (edge.toPort == "pool") {
        AttachSingleInput(wiring.pool, source, target, edge.toPort);
    } else if (edge.toPort == "density") {
        AttachSingleInput(wiring.density, source, target, edge.toPort);
    } else if (edge.toPort == "pass") {
        AttachSingleInput(wiring.pass, source, target, edge.toPort);
    } else if (edge.toPort == "cultures") {
        AttachSingleInput(wiring.cultures, source, target, edge.toPort);
    } else if (edge.toPort == "writes") {
        AttachSingleInput(wiring.writes, source, target, edge.toPort);
    } else if (edge.toPort == "requires") {
        wiring.requiredPredicates.push_back(&source);
    } else if (edge.toPort == "excludes") {
        wiring.excludedPredicates.push_back(&source);
    } else if (edge.toPort == "falloff") {
        wiring.falloffPredicates.push_back(&source);
    }
}

} // namespace

bool IsEcotopeGraphJson(std::string_view json) {
    return json.find(kGraphSchema) != std::string_view::npos;
}

EcotopeGraph EcotopeGraph::FromJson(std::string_view json) try {
    Require(json.size() <= maxGraphBytes, "ecotope graph file exceeds 256 KiB");
    const auto document = Parse(json);
    FieldsOptional(
        document, {"schema", "id", "kit_id", "tier", "ecotopes", "nodes", "edges"}, {"layout"});
    Require(Luminumbra::Core::JsonEquals(document.at("schema"), kGraphSchema),
            "unsupported ecotope graph schema");
    EcotopeGraph graph;
    graph.id = Id(document, "id");
    graph.kitId = Id(document, "kit_id");
    Require(document.at("tier").is_string(), "invalid ecotope tier");
    graph.tier = document.at("tier").get<std::string>();
    Require(graph.tier == "sim_data" || graph.tier == "client_cosmetic", "invalid ecotope tier");

    const auto& ecotopes = document.at("ecotopes");
    Require(ecotopes.is_array() && !ecotopes.empty() && ecotopes.size() <= 64, "expected ecotopes");
    for (const auto& entry : ecotopes) {
        Fields(entry, {"id", "biome", "channel"});
        EcotopeGraphEcotope eco;
        eco.id = Id(entry, "id");
        eco.biome = Id(entry, "biome");
        eco.channel = IntegerInRange(entry.at("channel"), 0, 7, "channel");
        graph.ecotopes.push_back(std::move(eco));
    }

    const auto& nodes = document.at("nodes");
    Require(nodes.is_array() && !nodes.empty() && nodes.size() <= maxNodes,
            "invalid ecotope graph node count");
    for (const auto& entry : nodes) {
        graph.nodes.push_back(ParseNode(entry));
    }

    const auto& edges = document.at("edges");
    Require(edges.is_array() && edges.size() <= maxEdges, "invalid ecotope graph edge count");
    for (const auto& entry : edges) {
        Fields(entry, {"from", "from_port", "to", "to_port"});
        graph.edges.push_back(
            {Id(entry, "from"), Id(entry, "from_port"), Id(entry, "to"), Id(entry, "to_port")});
    }

    if (document.contains("layout")) {
        graph.layout = ParseLayout(document.at("layout"));
    }
    return graph;
} catch (const Json::exception& error) {
    throw std::invalid_argument(std::string("invalid ecotope graph JSON: ") + error.what());
}

EcotopeGraph EcotopeGraph::FromEcotopeJson(std::string_view irJson) try {
    Require(irJson.size() <= 64 * 1024, "ecotope file exceeds 64 KiB");
    const auto document = Parse(irJson);
    Fields(document, {"schema", "kit_id", "id", "tier", "ecotopes"});
    Require(Luminumbra::Core::JsonEquals(document.at("schema"), kIrSchema),
            "unsupported ecotope schema");
    EcotopeGraph graph;
    graph.id = Id(document, "id");
    graph.kitId = Id(document, "kit_id");
    Require(document.at("tier").is_string(), "invalid ecotope tier");
    graph.tier = document.at("tier").get<std::string>();
    Require(graph.tier == "sim_data" || graph.tier == "client_cosmetic", "invalid ecotope tier");

    const auto& rows = document.at("ecotopes");
    Require(rows.is_array() && !rows.empty() && rows.size() <= 64, "expected ecotopes");
    Names seenEcotopes;
    for (std::size_t ecoIdx = 0; ecoIdx < rows.size(); ++ecoIdx) {
        const auto& row = rows.at(ecoIdx);
        Fields(row, {"id", "biome", "channel", "cultures", "rules"});
        EcotopeGraphEcotope eco;
        eco.id = Id(row, "id");
        eco.biome = Id(row, "biome");
        eco.channel = IntegerInRange(row.at("channel"), 0, 7, "channel");
        Require(seenEcotopes.insert(eco.id).second, "duplicate ecotope");
        graph.ecotopes.push_back(eco);

        std::string cultureNodeId;
        const auto& cultures = row.at("cultures");
        Require(cultures.is_array() && cultures.size() <= 32, "invalid culture filter");
        if (!cultures.empty()) {
            EcotopeGraphNode cultureNode;
            cultureNode.id = "e" + std::to_string(ecoIdx) + "_cultures";
            cultureNode.kind = Kind::CultureFilter;
            for (const auto& item : cultures) {
                Require(item.is_string(), "invalid culture");
                cultureNode.cultures.push_back(item.get<std::string>());
            }
            cultureNodeId = cultureNode.id;
            graph.nodes.push_back(std::move(cultureNode));
        }

        const auto& rules = row.at("rules");
        Require(rules.is_array() && !rules.empty() && rules.size() <= 64, "expected ecotope rules");
        for (std::size_t ruleIdx = 0; ruleIdx < rules.size(); ++ruleIdx) {
            LiftEcotopeRule(graph, ecoIdx, eco.id, cultureNodeId, ruleIdx, rules.at(ruleIdx));
        }
    }
    return graph;
} catch (const Json::exception& error) {
    throw std::invalid_argument(std::string("invalid ecotope JSON: ") + error.what());
}

std::string EcotopeGraph::toJson(bool includeLayout) const {
    Json root = Json::object();
    root["schema"] = kGraphSchema;
    root["id"] = id;
    root["kit_id"] = kitId;
    root["tier"] = tier;
    Json ecoArray = Json::array();
    for (const auto& eco : ecotopes) {
        ecoArray.push_back({
            {"biome", eco.biome},
            {"channel", eco.channel},
            {"id", eco.id},
        });
    }
    root["ecotopes"] = std::move(ecoArray);
    Json nodeArray = Json::array();
    for (const auto& node : nodes) {
        nodeArray.push_back(SerializeNode(node));
    }
    root["nodes"] = std::move(nodeArray);
    Json edgeArray = Json::array();
    for (const auto& edge : edges) {
        edgeArray.push_back({
            {"from", edge.from},
            {"from_port", edge.fromPort},
            {"to", edge.to},
            {"to_port", edge.toPort},
        });
    }
    root["edges"] = std::move(edgeArray);
    if (includeLayout && !layout.empty()) {
        root["layout"] = SerializeLayout(layout);
    }
    return root.dump();
}

std::string EcotopeGraph::layoutToJson() const {
    return SerializeLayout(layout).dump();
}

void EcotopeGraph::applyLayoutJson(std::string_view layoutJson) try {
    Require(layoutJson.size() <= maxGraphBytes, "ecotope graph layout exceeds 256 KiB");
    layout = ParseLayout(Parse(layoutJson));
} catch (const Json::exception& error) {
    throw std::invalid_argument(std::string("invalid ecotope graph layout JSON: ") + error.what());
}

std::string EcotopeGraph::compileToIr() const {
    ValidateGraphHeader(*this);
    const auto ecoById = IndexEcotopes(ecotopes);
    const auto nodeById = IndexNodes(nodes);

    std::vector<std::vector<std::size_t>> adjacency(nodes.size());
    std::set<std::tuple<std::string, std::string, std::string, std::string>> uniqueEdges;
    for (const auto& edge : edges) {
        const auto fromIt = nodeById.find(edge.from);
        Require(fromIt != nodeById.end(), "unknown source node " + edge.from);
        const auto toIt = nodeById.find(edge.to);
        Require(toIt != nodeById.end(), "unknown target node " + edge.to);
        Require(uniqueEdges.emplace(edge.from, edge.fromPort, edge.to, edge.toPort).second,
                "duplicate ecotope graph edge from " + edge.from + " to " + edge.to);
        adjacency.at(fromIt->second).push_back(toIt->second);
    }

    // Detect cycles across all node edges before port/IR checks so cyclic graphs
    // always produce a clear cycle diagnostic.
    DetectCycles(nodes, adjacency);

    std::map<std::string, RuleWiring> wirings;
    std::vector<std::vector<const EcotopeGraphNode*>> rulesByEcotope(ecotopes.size());
    for (const auto& node : nodes) {
        if (node.kind != Kind::RuleOutput) {
            continue;
        }
        const auto ecoIt = ecoById.find(node.ecotope);
        Require(ecoIt != ecoById.end(), "unknown ecotope " + node.ecotope);
        wirings[node.id].output = &node;
        rulesByEcotope.at(ecoIt->second).push_back(&node);
    }

    for (const auto& edge : edges) {
        const auto& source = nodes.at(nodeById.at(edge.from));
        const auto& target = nodes.at(nodeById.at(edge.to));
        ValidatePortCompatibility(source, target, edge);
        WireEdge(edge, source, target, wirings);
    }

    Json ecoArray = Json::array();
    for (std::size_t ecoIdx = 0; ecoIdx < ecotopes.size(); ++ecoIdx) {
        const auto& eco = ecotopes.at(ecoIdx);
        auto& outputs = rulesByEcotope.at(ecoIdx);
        Require(!outputs.empty(), "ecotope " + eco.id + " has no rule_output nodes");
        std::sort(outputs.begin(), outputs.end(), [](const auto* a, const auto* b) {
            return a->index < b->index;
        });
        for (std::size_t i = 0; i < outputs.size(); ++i) {
            Require(outputs.at(i)->index == static_cast<int>(i),
                    "ecotope " + eco.id + " rule indices must be contiguous starting at 0");
        }
        const auto& firstWiring = wirings.at(outputs.front()->id);
        const std::vector<std::string> expectedCultures = firstWiring.cultures != nullptr
                                                              ? firstWiring.cultures->cultures
                                                              : std::vector<std::string>{};
        Json rulesArray = Json::array();
        for (const auto* outNode : outputs) {
            const auto& wiring = wirings.at(outNode->id);
            const std::vector<std::string> actualCultures =
                wiring.cultures != nullptr ? wiring.cultures->cultures : std::vector<std::string>{};
            Require(actualCultures == expectedCultures,
                    "conflicting culture_filter inputs for ecotope " + eco.id);
            rulesArray.push_back(BuildRuleJson(wiring));
        }
        ecoArray.push_back({
            {"biome", eco.biome},
            {"channel", eco.channel},
            {"cultures", expectedCultures},
            {"id", eco.id},
            {"rules", std::move(rulesArray)},
        });
    }

    Json root = {
        {"ecotopes", std::move(ecoArray)},
        {"id", id},
        {"kit_id", kitId},
        {"schema", kIrSchema},
        {"tier", tier},
    };
    return root.dump();
}

std::string EcotopeGraph::HashIr(std::string_view canonicalIrJson) {
    return Props::Digest(canonicalIrJson);
}

std::string EcotopeGraph::irHash() const {
    return HashIr(compileToIr());
}

EcotopeRules EcotopeGraph::compile(const BiomeTable& biomes,
                                   const Authoring::VariationSets& pools,
                                   const EcotopeRules::Classify& classify) const {
    const std::array<std::string, 1> files{compileToIr()};
    return EcotopeRules::Compile(files, biomes, pools, classify);
}

EcotopeRules EcotopeGraph::Compile(std::span<const EcotopeGraph> graphs,
                                   const BiomeTable& biomes,
                                   const Authoring::VariationSets& pools,
                                   const EcotopeRules::Classify& classify) {
    std::vector<std::string> files;
    files.reserve(graphs.size());
    for (const auto& graph : graphs) {
        files.push_back(graph.compileToIr());
    }
    return EcotopeRules::Compile(files, biomes, pools, classify);
}

} // namespace Luminumbra::World
