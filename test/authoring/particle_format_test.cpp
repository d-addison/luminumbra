#include "luminumbra_common/authoring/ParticleBake.h"
#include "luminumbra_common/authoring/PrefabDigest.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::Authoring;
using Json = nlohmann::json;
constexpr auto kFile = "example.json";

Json Effect() {
    return Json::parse(R"json({
        "schema":"luminumbra.particle_system.v1", "id":"example",
        "units":{"length":"m","time":"s","velocity":"m/s","acceleration":"m/s2",
                 "angle":"rad","color":"linear_rgb","up":"+Y"},
        "simulation_hz":60,"seed":42,"anchor":"source","bounds_radius_m":10,
        "max_particles":128,
        "parameters":{
            "heat":{"type":"float","range":[0,1],"default":1},
            "wind":{"type":"vec3","default":[0,0,0]},
            "phase":{"type":"enum","values":["on","off"],"default":"on"}
        },
        "emitters":[{
            "id":"mist","space":"world","max_particles":4,"enabled_phases":["on"],
            "modules":[
                {"op":"spawn","mode":"rate","per_second":2,"scale":"$heat","lifetime_s":[1,2]},
                {"op":"wind","value":"$wind","response":0.5},
                {"op":"life","opacity":[[0,1],[0.5,0.75],[1,0]],
                 "color":[[0,[1,0,0]],[1,[0,1,0]]]},
                {"op":"render","kind":"billboard","blend":"premultiplied"}
            ]
        }]
    })json");
}

ParticleResult Parse(const Json& source) {
    return ParseParticleSystem(source.dump(), kFile);
}

void Rejected(const ParticleResult& result, const std::string& code, const std::string& path) {
    EXPECT_FALSE(result.system.has_value());
    const auto& errors = result.diagnostics;
    EXPECT_TRUE(std::any_of(errors.begin(),
                            errors.end(),
                            [&](const auto& error) {
                                return error.code == code && error.pointer == path &&
                                       error.file == kFile && !error.allowed.empty() &&
                                       !error.message.empty();
                            }))
        << code << " at " << path << " missing in " << Json(errors).dump();
}

void RejectChange(Json effect,
                  const std::string& path,
                  const Json& replacement,
                  const std::string& code) {
    SCOPED_TRACE(path);
    effect.at(Json::json_pointer(path)) = replacement;
    Rejected(Parse(effect), code, path);
}

Json Child(const std::string& id) {
    auto emitter = Effect().at("emitters").front();
    emitter.at("id") = id;
    emitter.at("modules").front() = {{"op", "spawn"}, {"mode", "event"}, {"lifetime_s", {1, 1}}};
    return emitter;
}

void Trigger(Json& emitter, const std::string& target) {
    auto& modules = emitter.at("modules");
    const Json event = {{"op", "event"}, {"on", "death"}, {"emit", target}, {"count", 1}};
    modules.insert(modules.end() - 1, event);
}

TEST(ParticleFormat, StrictJsonVersionAndFieldPaths) {
    const auto original = Effect();
    ASSERT_TRUE(Parse(original).system.has_value());
    for (const auto version : {"v0", "v2"})
        RejectChange(original,
                     "/schema",
                     std::string("luminumbra.particle_system.") + version,
                     "unsupported_version");
    RejectChange(original, "/simulation_hz", 30, "invalid_constant");
    RejectChange(original, "/units/up", "+Z", "invalid_constant");
    RejectChange(original, "/emitters/0/modules/1/op", "unknown", "unknown_module");
    RejectChange(original, "/emitters/0/modules/3/kind", "unknown", "invalid_choice");
    RejectChange(original, "/emitters/0/space", "screen", "invalid_choice");
    RejectChange(original, "/seed", 1.5, "type");
    RejectChange(original, "/seed", -1, "range");
    RejectChange(original, "/max_particles", 0, "range");
    RejectChange(original, "/bounds_radius_m", 0, "range");
    RejectChange(original, "/parameters/heat/default", 2, "range");
    RejectChange(original, "/parameters/phase/default", "missing", "invalid_choice");
    RejectChange(original, "/parameters/phase/values/1", "on", "duplicate_value");
    RejectChange(original, "/emitters/0/enabled_phases/0", "missing", "phase");
    RejectChange(original, "/emitters/0/modules/0/lifetime_s/1", 0.5, "range_order");

    auto broken = original;
    broken.erase("anchor");
    broken["checker"] = "pinned";
    broken["unexpected~/name"] = true;
    broken.at("emitters").front().at("modules").front()["count"] = 2;
    const auto result = Parse(broken);
    ASSERT_EQ(result.diagnostics.size(), 4u);
    Rejected(result, "required", "/anchor");
    Rejected(result, "unknown_field", "/checker");
    Rejected(result, "unknown_field", "/unexpected~0~1name");
    Rejected(result, "unknown_field", "/emitters/0/modules/0/count");

    const auto text = original.dump();
    Rejected(ParseParticleSystem("{\"id\":\"other\"," + text.substr(1), kFile), "json", "");
    Rejected(ParseParticleSystem(text + std::string(1, '\0'), kFile), "json", "");
    for (const std::string literal : {"NaN", "Infinity", "1e999", "\"\xff\""}) {
        auto invalid = text;
        invalid.replace(invalid.find("42"), 2, literal);
        Rejected(ParseParticleSystem(invalid, kFile), "json", "");
    }
}

TEST(ParticleFormat, DiagnosticLimitAndDocumentBudgets) {
    auto effect = Effect();
    auto text = effect.dump();
    text.resize(1'000'000, ' ');
    ASSERT_TRUE(ParseParticleSystem(text, kFile).system.has_value());
    Rejected(ParseParticleSystem(text + " ", kFile), "size", "");

    effect["editor"] = {{"notes", ""}};
    effect.at("editor").at("notes") = std::string(65536 - effect.at("editor").dump().size(), 'a');
    ASSERT_TRUE(Parse(effect).system.has_value());
    effect.at("editor").at("notes").get_ref<std::string&>().push_back('a');
    Rejected(Parse(effect), "size", "/editor");
    RejectChange(effect, "/editor", Json::array(), "type");

    Json nested = 1;
    for (int level = 0; level < 30; ++level)
        nested = Json::array({nested});
    effect["editor"] = {{"notes", nested}};
    ASSERT_TRUE(Parse(effect).system.has_value());
    effect["editor"]["notes"] = Json::array({nested});
    Rejected(Parse(effect), "json", "");
    effect.erase("editor");

    for (std::size_t i = 0; i <= kParticleDiagnosticLimit; ++i)
        effect["bad" + std::to_string(i)] = true;
    const auto invalid = Parse(effect);
    ASSERT_EQ(invalid.diagnostics.size(), 64u);
    EXPECT_EQ(Json(invalid.diagnostics.front()).at("severity"), "error");
    effect["schema"] = "future";
    const auto future = Parse(effect);
    Rejected(future, "unsupported_version", "/schema");
    EXPECT_EQ(future.diagnostics.size(), 1u);
    // 36 MiB pixel budget plus 4 KiB of KTX2 headers and metadata per texture (up to 16).
    EXPECT_EQ(ParticleSystemSchema().at("x-maxTotalTextureBytes").get<std::size_t>(),
              std::size_t{36} * 1024 * 1024 + std::size_t{16} * 4096);
}

TEST(ParticleFormat, IndependentDiagnosticsAndSchemaTypes) {
    auto effect = Effect();
    RejectChange(effect, "/seed", 1e20, "range");
    RejectChange(effect, "/simulation_hz", "60", "type");
    RejectChange(effect, "/units/up", false, "type");
    RejectChange(effect, "/emitters/0/modules/1/op", 0, "type");
    RejectChange(effect, "/emitters/0/modules/3/kind", false, "type");
    RejectChange(effect, "/emitters/0/modules/2", {{"op", "life"}}, "required");
    for (int i = 0; i < 30; ++i)
        effect.at("parameters")["extra" + std::to_string(i)] = effect.at("parameters").at("heat");
    const auto result = Parse(effect);
    Rejected(result, "capacity", "/parameters");
    EXPECT_EQ(result.diagnostics.size(), 1u);
}

TEST(ParticleFormat, DefaultsComeFromSchemaWithoutRewritingTheSource) {
    auto effect = Effect();
    effect["attachments"] =
        Json::array({{{"kind", "sound"}, {"event", "ring"}, {"anchor", "source"}}});
    const auto result = Parse(effect);
    if (!result.system)
        FAIL() << Json(result.diagnostics).dump();
    const auto& schema = ParticleSystemSchema();
    const auto& rules = schema.at("$defs");
    const auto& system = *result.system;
    const auto& definition = system.definition();
    EXPECT_EQ(definition.at("priority"), schema.at("properties").at("priority").at("default"));
    EXPECT_EQ(definition.at("attachments").front().at("gain"),
              rules.at("sound").at("properties").at("gain").at("default"));
    const auto& modules = system.emitters().front().modules;
    EXPECT_EQ(modules.at(2).fields.at("interpolation"),
              rules.at("life").at("properties").at("interpolation").at("default"));
    EXPECT_EQ(modules.back().fields.at("depth_fade_m"),
              rules.at("billboard").at("properties").at("depth_fade_m").at("default"));
    EXPECT_EQ(modules.front().fields.at("scale"), "$heat");
    EXPECT_EQ(Json::parse(system.formatted()), effect);
    EXPECT_EQ(system.bakeSource(), effect.dump());
}

TEST(ParticleFormat, ParameterSitesAndLinearCurves) {
    auto effect = Effect();
    auto& modules = effect.at("emitters").front().at("modules");
    const auto implicit = Parse(effect);
    if (!implicit.system)
        FAIL() << Json(implicit.diagnostics).dump();
    const auto& curves = implicit.system->emitters().front().modules.at(2).curves;
    ASSERT_EQ(curves.size(), 2u);
    EXPECT_EQ(curves.front().field, "color");
    EXPECT_DOUBLE_EQ(curves.front().sample(0.25).at(0), 0.75);
    EXPECT_DOUBLE_EQ(curves.front().sample(0.25).at(1), 0.25);
    EXPECT_DOUBLE_EQ(curves.back().sample(0.75).front(), 0.375);
    EXPECT_DOUBLE_EQ(curves.back().sample(0).front(), 1);
    EXPECT_DOUBLE_EQ(curves.back().sample(1).front(), 0);
    EXPECT_EQ(curves.front().sample(-0.1), (std::array<double, 3>{1, 0, 0}));
    EXPECT_EQ(curves.front().sample(1.5), (std::array<double, 3>{0, 1, 0}));
    EXPECT_DOUBLE_EQ(curves.back().sample(-0.1).front(), 1);
    EXPECT_DOUBLE_EQ(curves.back().sample(1.5).front(), 0);
    EXPECT_DOUBLE_EQ(curves.back().sample(std::numeric_limits<double>::quiet_NaN()).front(), 0);
    EXPECT_EQ(ParticleCurve{}.sample(0.5), (std::array<double, 3>{0, 0, 0}));
    modules.at(2)["interpolation"] = "linear";
    const auto named = Parse(effect);
    if (!named.system)
        FAIL() << Json(named.diagnostics).dump();
    const auto& life = named.system->emitters().front().modules.at(2);
    EXPECT_DOUBLE_EQ(life.curves.back().sample(0.75).front(), 0.375);

    const std::string base = "/emitters/0/modules/";
    RejectChange(effect, base + "2/interpolation", "cubic", "invalid_constant");
    RejectChange(effect, base + "2/opacity/0/0", 0.1, "curve_age");
    RejectChange(effect, base + "2/opacity/1/0", 0, "curve_age");
    RejectChange(effect, base + "2/opacity/2/0", 0.9, "curve_age");
    RejectChange(effect, base + "2/opacity/2/1", 1.1, "range");
    RejectChange(effect, base + "2/opacity", "$heat", "type");
    RejectChange(effect, base + "2/opacity/0/1", "$heat", "type");
    RejectChange(effect, base + "2/color/0/1", "$wind", "type");
    RejectChange(effect, base + "2/color/0/1/1", "$heat", "type");
    RejectChange(effect, base + "0/lifetime_s/1", "$heat", "type");
    RejectChange(effect, base + "0/scale", "$wind", "parameter");
    RejectChange(effect, base + "0/scale", "$absent", "parameter");
    RejectChange(effect, base + "1/value", "$heat", "parameter");
    RejectChange(effect, base + "1/value", "wind", "invalid_string");
    RejectChange(effect, base + "1/response", "$heat", "type");

    modules.at(1)["value"] = {0, 0, 0};
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, base + "1/value/0", "$heat", "type");
    RejectChange(effect, base + "1/value", {0, 0}, "capacity");
    RejectChange(effect, base + "1/value", {0, 0, 0, 0}, "capacity");
    effect.at("parameters").at("heat").at("range").back() = 17;
    Rejected(Parse(effect), "parameter_range", base + "0/scale");
}

TEST(ParticleFormat, EmitterBudgetsAndModuleOrder) {
    auto effect = Effect();
    auto& emitter = effect.at("emitters").front();
    auto& modules = emitter.at("modules");
    modules.front() = {{"op", "spawn"}, {"mode", "persistent"}, {"count", 4}};
    effect["max_particles"] = 4;
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, "/emitters/0/modules/0/count", 5, "capacity");
    RejectChange(effect, "/max_particles", 3, "capacity");
    {
        auto pair = effect;
        pair.at("emitters").push_back(Child("second"));
        pair["max_particles"] = 8;
        ASSERT_TRUE(Parse(pair).system.has_value());
        RejectChange(pair, "/max_particles", 7, "capacity");
    }
    std::swap(modules.front(), modules.back());
    Rejected(Parse(effect), "module_order", "/emitters/0/modules");
    std::swap(modules.front(), modules.back());
    modules.at(1) = modules.front();
    Rejected(Parse(effect), "module_order", "/emitters/0/modules/1/op");

    modules.at(1) = {{"op", "velocity"}, {"direction", {0, 1, 0}}, {"speed_mps", {0, 1}}};
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, "/emitters/0/modules/1/direction", {0, 0, 0}, "direction");
    for (double tiny : {1e-200, 1e-25, 0.999999e-6})
        RejectChange(effect, "/emitters/0/modules/1/direction", {tiny, 0, 0}, "direction");
    modules.at(1).at("direction") = {0, 0, 1e-6};
    ASSERT_TRUE(Parse(effect).system.has_value());
    modules.back()["flipbook"] = "unknown";
    Rejected(Parse(effect), "reference", "/emitters/0/modules/3/flipbook");
}

TEST(ParticleFormat, ChildGraphIncludingSharedTargets) {
    auto effect = Effect();
    auto& emitters = effect.at("emitters");
    Trigger(emitters.front(), "middle");
    emitters.push_back(Child("middle"));
    Trigger(emitters.back(), "leaf");
    emitters.push_back(Child("leaf"));
    Trigger(emitters.front(), "leaf");
    effect["events"] = Json::array(
        {{{"on", "phase_change"}, {"from", "on"}, {"to", "off"}, {"emit", "leaf"}, {"count", 4}}});
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, "/events/0/emit", "missing", "reference");
    RejectChange(effect, "/events/0/emit", "mist", "event_target");
    RejectChange(effect, "/events/0/count", 5, "capacity");
    RejectChange(effect, "/events/0/to", "on", "phase");
    RejectChange(effect, "/emitters/0/modules/3/emit", "absent", "reference");

    Trigger(emitters.back(), "leaf");
    Rejected(Parse(effect), "cycle", "/emitters/2/modules/3/emit");
    emitters.back().at("modules").at(3).at("emit") = "end";
    emitters.push_back(Child("end"));
    Rejected(Parse(effect), "depth", "/emitters/0/modules/3/emit");
}

TEST(ParticleFormat, TransitionConsumesFirstGeneration) {
    auto effect = Effect();
    auto& emitters = effect.at("emitters");
    emitters.push_back(Child("first"));
    Trigger(emitters.back(), "second");
    emitters.push_back(Child("second"));
    Trigger(emitters.back(), "last");
    emitters.push_back(Child("last"));
    effect["events"] = Json::array({{{"on", "phase_change"},
                                     {"from", "on"},
                                     {"to", "off"},
                                     {"emit", "second"},
                                     {"count", 1}}});
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, "/events/0/emit", "first", "depth");
}

TEST(ParticleFormat, InputCurvesPhasesAndQuality) {
    auto effect = Effect();
    auto& emitter = effect.at("emitters").front();
    auto& modules = emitter.at("modules");
    modules.front()["per_second"] = {{"input", "$heat"}, {"curve", {{0, 2}, {1, 10}}}};
    modules.front()["accept_events"] = true;
    modules.front()["warm_up_s"] = 2;
    modules.back()["emission_gain"] = "$heat";
    emitter["minimum_quality"] = "medium";
    emitter["enabled_looks"] = {"painted"};
    effect.at("parameters")["look"] = {
        {"type", "enum"}, {"values", {"realistic", "painted"}}, {"default", "realistic"}};
    effect["quality_policy"] = {0.25, 0.5, 0.75, 1};
    effect["category"] = "effect";
    effect["events"] = Json::array(
        {{{"on", "phase_change"}, {"from", "off"}, {"to", "on"}, {"emit", "mist"}, {"count", 1}}});
    effect["attachments"] = Json::parse(R"json([
       {"kind":"point_light","anchor":"source","radius_m":{"input":"$heat",
        "curve":[[0,1.5],[1,7]]},"color":{"input":"$heat","curve":[[0,[1,0,0]],[1,[1,1,0]]]},
        "casts_shadow":true,"intensity":"$heat","wind":"$wind","enabled_phases":["on"]},
       {"kind":"distortion","anchor":"source","size_m":[1,2],"offset_m":[0,1,0],
        "wind":"$wind","minimum_quality":"ultra","enabled_phases":["on"],
        "max_displacement_px":2}
    ])json");
    const auto parsed = Parse(effect);
    if (!parsed.system)
        FAIL() << Json(parsed.diagnostics).dump();
    const auto& curves = parsed.system->emitters().front().modules.front().curves;
    ASSERT_EQ(curves.size(), 1u);
    EXPECT_EQ(curves.front().input, "heat");
    EXPECT_DOUBLE_EQ(curves.front().sample(0.25).front(), 4.0);
    EXPECT_TRUE(LoadParticleBake(BakeParticleSystem(*parsed.system), kFile).system);
    RejectChange(effect, "/attachments/0/radius_m/input", "$wind", "parameter");
    RejectChange(effect, "/attachments/0/radius_m/curve/0/1", 0, "range");
    RejectChange(effect, "/attachments/0/color/curve/1/1/2", 1.01, "range");
    RejectChange(effect, "/attachments/0/color/curve/1/0", 0.9, "curve_age");
    RejectChange(effect, "/attachments/0/enabled_phases/0", "typo", "phase");
    RejectChange(effect, "/attachments/1/enabled_phases/0", "typo", "phase");
    RejectChange(effect, "/attachments/1/wind", "$heat", "parameter");
    RejectChange(effect, "/emitters/0/enabled_looks/0", "typo", "look");
    RejectChange(effect, "/quality_policy/2", 1.1, "range");
    RejectChange(effect, "/emitters/0/minimum_quality", "maximum", "invalid_choice");
    RejectChange(effect, "/emitters/0/modules/0/warm_up_s", 5.01, "range");
    modules.front()["accept_events"] = false;
    Rejected(Parse(effect), "event_target", "/events/0/emit");
    modules.front()["accept_events"] = true;
    effect.at("parameters").at("heat").at("range").back() = 2;
    Rejected(Parse(effect), "parameter_range", "/attachments/0/radius_m/input");
    Rejected(Parse(effect), "parameter_range", "/emitters/0/modules/0/per_second/input");
}

TEST(ParticleFormat, IdsAreOptionalStableAndFileWide) {
    auto effect = Effect();
    auto& emitters = effect.at("emitters");
    emitters.front().at("modules").front()["id"] = "origin";
    emitters.push_back(Child("leaf"));
    effect["events"] = Json::array({{{"on", "phase_change"},
                                     {"from", "on"},
                                     {"to", "off"},
                                     {"emit", "leaf"},
                                     {"count", 1},
                                     {"id", "off_event"}}});
    effect["attachments"] = Json::array({{{"kind", "sound"},
                                          {"id", "tone"},
                                          {"event", "ring"},
                                          {"anchor", "source"},
                                          {"gain", "$heat"}}});
    ASSERT_TRUE(Parse(effect).system.has_value());
    std::swap(emitters.front(), emitters.back());
    const auto result = Parse(effect);
    if (!result.system)
        FAIL() << Json(result.diagnostics).dump();
    EXPECT_EQ(result.system->emitters().back().modules.front().id, "origin");
    RejectChange(effect, "/emitters/1/id", "leaf", "duplicate_id");
    RejectChange(effect, "/emitters/1/modules/0/id", "tone", "duplicate_id");
    RejectChange(effect, "/events/0/id", "origin", "duplicate_id");
    RejectChange(effect, "/id", "off_event", "duplicate_id");
}

TEST(ParticleFormat, CollectionLimitsIncludeTheLastElement) {
    auto effect = Effect();
    auto& parameters = effect.at("parameters");
    const auto extra = parameters.at("heat");
    for (int i = 0; i < 29; ++i)
        parameters["input" + std::to_string(i)] = extra;
    auto& phases = parameters.at("phase").at("values");
    for (int i = 0; i < 14; ++i)
        phases.push_back("state" + std::to_string(i));
    auto& emitters = effect.at("emitters");
    emitters.front().at("enabled_phases") = phases;
    auto& modules = emitters.front().at("modules");
    auto& opacity = modules.at(2).at("opacity");
    opacity.clear();
    for (int i = 0; i < 32; ++i)
        opacity.push_back({static_cast<double>(i) / 31, 1});
    const Json drag = {{"op", "drag"}, {"per_second", 1}};
    for (int i = 0; i < 28; ++i)
        modules.insert(modules.end() - 1, drag);
    for (int i = 0; i < 31; ++i)
        emitters.push_back(Child("child" + std::to_string(i)));

    effect["events"] = Json::array();
    for (int i = 0; i < 32; ++i)
        effect.at("events").push_back({{"on", "phase_change"},
                                       {"from", "on"},
                                       {"to", "off"},
                                       {"emit", "child0"},
                                       {"count", 1}});
    effect["attachments"] = Json::array();
    for (int i = 0; i < 16; ++i)
        effect.at("attachments")
            .push_back({{"kind", "sound"}, {"event", "ring"}, {"anchor", "source"}});
    const auto accepted = Parse(effect);
    ASSERT_TRUE(accepted.system.has_value()) << Json(accepted.diagnostics).dump();
    const auto overflow = [&](const std::string& path, const Json& additional) {
        auto large = effect;
        large.at(Json::json_pointer(path)).push_back(additional);
        Rejected(Parse(large), "capacity", path);
    };
    overflow("/emitters", Child("extra"));
    overflow("/parameters/phase/values", "new");
    overflow("/emitters/0/enabled_phases", "new");
    overflow("/emitters/0/modules", drag);
    overflow("/emitters/0/modules/2/opacity", {1, 1});
    overflow("/events", effect.at("events").front());
    overflow("/attachments", effect.at("attachments").front());
    parameters["additional"] = extra;
    Rejected(Parse(effect), "capacity", "/parameters");
}

TEST(ParticleFormat, IntegerIdentifierAndBurstLimits) {
    auto effect = Effect();
    effect["id"] = std::string(64, 'a');
    effect["seed"] = 4294967295ULL;
    effect["priority"] = 255;
    effect["max_particles"] = 65536;
    effect.at("emitters").front().at("max_particles") = 65536;
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, "/id", std::string(65, 'a'), "invalid_string");
    RejectChange(effect, "/seed", 4294967296ULL, "range");
    RejectChange(effect, "/priority", 256, "range");
    RejectChange(effect, "/max_particles", 65537, "range");
    RejectChange(effect, "/emitters/0/max_particles", 65537, "range");

    const auto parameter = std::string(64, 'v');
    effect.at("parameters")[parameter] = effect.at("parameters").at("heat");
    effect.at("emitters").front().at("modules").front().at("scale") = "$" + parameter;
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, "/emitters/0/modules/0/scale", "$" + parameter + "z", "invalid_string");
    effect.at("parameters")[parameter + "z"] = effect.at("parameters").at("heat");
    Rejected(Parse(effect), "invalid_string", "/parameters/" + parameter + "z");
    effect.at("parameters").erase(parameter + "z");

    auto& emitters = effect.at("emitters");
    emitters.front().at("max_particles") = 1;
    Trigger(emitters.front(), "child");
    emitters.front().at("modules").at(3).at("count") = 256;
    emitters.push_back(Child("child"));
    emitters.back().at("max_particles") = 65535;
    ASSERT_TRUE(Parse(effect).system.has_value());
    RejectChange(effect, "/emitters/0/modules/3/count", 257, "range");
}

std::uint32_t Word(const std::vector<std::uint8_t>& bytes, std::size_t at) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= static_cast<std::uint32_t>(bytes.at(at + i)) << (8 * i);
    return value;
}

TEST(ParticleFormat, RoundTripDigestAndEditorIsolation) {
    auto effect = Effect();
    const auto parsed = Parse(effect);
    if (!parsed.system)
        FAIL() << Json(parsed.diagnostics).dump();
    const auto bytes = BakeParticleSystem(*parsed.system);
    EXPECT_EQ(bytes, BakeParticleSystem(*parsed.system));
    ASSERT_GT(bytes.size(), 92u);
    EXPECT_EQ(Word(bytes, 4), 1u);
    EXPECT_EQ(Word(bytes, 72), 92u);
    EXPECT_EQ(Word(bytes, 88), bytes.size());
    const auto modules = Word(bytes, 76);
    const auto curves = Word(bytes, 80);
    const auto assets = Word(bytes, 84);
    EXPECT_LT(modules, curves);
    EXPECT_LT(curves, assets);
    EXPECT_EQ(Word(bytes, modules), 1u);
    EXPECT_EQ(Word(bytes, curves), 5u); // "color"
    EXPECT_EQ(Word(bytes, assets), 0u);
    const auto canonical = effect.dump();
    const auto digest = Luminumbra::Authoring::Detail::Sha256(
        {reinterpret_cast<const std::uint8_t*>(canonical.data()), canonical.size()});
    EXPECT_EQ(std::string(bytes.begin() + 8, bytes.begin() + 72), digest);

    effect["editor"] = {{"notes", "free text"}, {"positions", {1, 2}}, {"handles", nullptr}};
    const auto edited = Parse(effect);
    if (!edited.system)
        FAIL() << Json(edited.diagnostics).dump();
    EXPECT_TRUE(Json::parse(edited.system->formatted()).contains("editor"));
    EXPECT_EQ(bytes, BakeParticleSystem(*edited.system));
    const auto loaded = LoadParticleBake(bytes, kFile);
    if (!loaded.system)
        FAIL() << Json(loaded.diagnostics).dump();
    EXPECT_EQ(loaded.system->definition(), parsed.system->definition());
    EXPECT_EQ(loaded.system->formatted(), parsed.system->formatted());
    EXPECT_FALSE(loaded.system->definition().contains("editor"));
    EXPECT_EQ(bytes, BakeParticleSystem(*loaded.system));
    effect["seed"] = 43;
    const auto changed = Parse(effect);
    if (!changed.system)
        FAIL() << Json(changed.diagnostics).dump();
    EXPECT_NE(bytes, BakeParticleSystem(*changed.system));
    Rejected(LoadParticleBake(bytes, kFile, changed.system->sourceDigest()), "stale_bake", "");
    EXPECT_TRUE(LoadParticleBake(bytes, kFile, edited.system->sourceDigest()).system);
}

TEST(ParticleFormat, OversizeBakeAndSectionsFailBeforeSourceAdmission) {
    std::vector<std::uint8_t> invalid(kMaxParticleBakeBytes);
    Rejected(LoadParticleBake(invalid, kFile), "bake_header", "");
    invalid.push_back(0);
    Rejected(LoadParticleBake(invalid, kFile), "bake_bounds", "");

    const auto parsed = Parse(Effect());
    if (!parsed.system)
        FAIL() << Json(parsed.diagnostics).dump();
    const auto bytes = BakeParticleSystem(*parsed.system);
    for (const auto& [slot, limit] : {std::pair{76u, 1'000'000u},
                                      std::pair{80u, 128u * 1024},
                                      std::pair{84u, 4u * 1024 * 1024},
                                      std::pair{88u, 8192u}}) {
        SCOPED_TRACE(slot);
        const auto length = Word(bytes, slot) - Word(bytes, slot - 4);
        ASSERT_LE(length, limit);
        for (const auto size : {limit, limit + 1}) {
            const auto extra = size - length;
            auto padded = bytes;
            padded.resize(bytes.size() + extra);
            padded.at(8) = 0; // Only an admitted directory may reach digest verification.
            for (auto index = slot; index <= 88; index += 4) {
                const auto offset = Word(bytes, index) + extra;
                for (unsigned i = 0; i < 4; ++i)
                    padded.at(index + i) = static_cast<std::uint8_t>(offset >> (8 * i));
            }
            Rejected(
                LoadParticleBake(padded, kFile), size == limit ? "bake_digest" : "bake_bounds", "");
        }
    }
}

struct GroupedNumbers final : std::numpunct<char> {
    std::string do_grouping() const override {
        return "\1";
    }
    char do_thousands_sep() const override {
        return '.';
    }
    char do_decimal_point() const override {
        return ',';
    }
};

struct RestoreLocale {
    std::locale original;
    ~RestoreLocale() {
        std::locale::global(original);
    }
};

TEST(ParticleFormat, GroupingCannotChangeDigestWidthOrBakeBytes) {
    const auto original = Parse(Effect());
    if (!original.system)
        FAIL() << Json(original.diagnostics).dump();
    const auto bytes = BakeParticleSystem(*original.system);
    RestoreLocale restore;
    std::locale::global(std::locale(std::locale::classic(), new GroupedNumbers));
    EXPECT_EQ(Luminumbra::Authoring::Detail::Sha256({}),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(bytes, BakeParticleSystem(*original.system));
    EXPECT_TRUE(LoadParticleBake(bytes, kFile).system);
}

// Two one-pixel layers with distinct RGBA samples for each flipbook texture.
void WriteSwatch(const std::filesystem::path& file, unsigned index) {
    std::array<unsigned char, 204> bytes{
        0xab, 0x4b, 0x54, 0x58, 0x20, 0x32, 0x30, 0xbb, 0x0d, 0x0a, 0x1a, 0x0a};
    bytes.at(12) = 37;
    for (auto offset : {16, 20, 24, 36, 40})
        bytes.at(offset) = 1;
    bytes.at(32) = 2;
    bytes.at(48) = 104;
    bytes.at(52) = 92;
    bytes.at(80) = 196;
    bytes.at(88) = bytes.at(96) = 8;
    bytes.at(104) = 92;
    bytes.at(112) = 2;
    bytes.at(114) = 88;
    bytes.at(116) = bytes.at(117) = bytes.at(118) = 1;
    bytes.at(124) = 4;
    for (unsigned i = 0; i < 4; ++i) {
        const auto start = 132 + i * 16;
        bytes.at(start) = static_cast<unsigned char>(8 * i);
        bytes.at(start + 2) = 7;
        bytes.at(start + 3) = static_cast<unsigned char>(i == 3 ? 15 : i);
        bytes.at(start + 12) = 255;
    }
    for (unsigned i = 0; i < 8; ++i)
        bytes.at(196 + i) = static_cast<unsigned char>(index * 37 + i * 13);
    std::ofstream stream(file, std::ios::binary);
    stream.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    stream.close();
    ASSERT_TRUE(stream.good());
}

TEST(ParticleFormat, CompleteFireExamplesBakeIdenticallyAcrossLocales) {
    namespace fs = std::filesystem;
    const auto root =
        fs::temp_directory_path() / ("lumfx-" + std::to_string(std::random_device{}()));
    ASSERT_TRUE(fs::create_directory(root));
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    } cleanup{root};
    ASSERT_TRUE(fs::create_directory(root / "maps"));
    unsigned index = 0;
    for (const auto* name : {"natural", "paint", "flow", "smoke"})
        WriteSwatch(root / "maps" / (std::string(name) + ".ktx2"), ++index);
    const auto& examples = ParticleSystemSchema().at("examples");
    ASSERT_EQ(examples.size(), 2u);
    ASSERT_EQ(examples.front().at("id"), "camp_fire");
    ASSERT_EQ(examples.back().at("id"), "torch");
    for (const auto& example : examples) {
        const auto file = root / (example.at("id").get<std::string>() + ".json");
        std::ofstream(file, std::ios::binary) << example.dump();
        const auto parsed = ReadParticleSystem(file);
        if (!parsed.system)
            FAIL() << Json(parsed.diagnostics).dump();
        const auto bytes = BakeParticleSystem(*parsed.system);
        const auto again = ReadParticleSystem(file);
        if (!again.system)
            FAIL() << Json(again.diagnostics).dump();
        EXPECT_EQ(bytes, BakeParticleSystem(*again.system));
        RestoreLocale restore;
        std::locale::global(std::locale(std::locale::classic(), new GroupedNumbers));
        const auto grouped = ReadParticleSystem(file);
        if (!grouped.system)
            FAIL() << Json(grouped.diagnostics).dump();
        EXPECT_EQ(bytes, BakeParticleSystem(*grouped.system));
        const auto refreshed = ReadParticleSystem(file, ParticleChecksums::Refresh);
        if (!refreshed.system)
            FAIL() << Json(refreshed.diagnostics).dump();
        EXPECT_EQ(bytes, BakeParticleSystem(*refreshed.system));
        const auto loaded = LoadParticleBake(bytes, file);
        if (!loaded.system)
            FAIL() << Json(loaded.diagnostics).dump();
        EXPECT_EQ(loaded.system->definition(), parsed.system->definition());
        const auto& emitters = loaded.system->emitters();
        const auto smoke = std::find_if(
            emitters.begin(), emitters.end(), [](const auto& row) { return row.id == "smoke"; });
        ASSERT_NE(smoke, emitters.end());
        const auto& rates = smoke->modules.front().curves;
        ASSERT_EQ(rates.size(), 2u);
        EXPECT_EQ(rates.front().field, "per_second");
        EXPECT_EQ(rates.front().input, "rain");
        EXPECT_DOUBLE_EQ(rates.front().sample(0).front(), 3.5);
        EXPECT_DOUBLE_EQ(rates.front().sample(0.5).front(), 6.75);
        EXPECT_DOUBLE_EQ(rates.front().sample(1).front(), 10);
        EXPECT_EQ(rates.back().field, "scale");
        EXPECT_EQ(rates.back().input, "fuel");
        EXPECT_LT(rates.back().sample(0).front(), rates.back().sample(1).front());
    }
}

TEST(ParticleFormat, EveryTruncationAndSingleByteCorruptionIsRefused) {
    const auto effect = Parse(Effect());
    if (!effect.system)
        FAIL() << Json(effect.diagnostics).dump();
    const auto bytes = BakeParticleSystem(*effect.system);
    ASSERT_TRUE(LoadParticleBake(bytes, kFile).system.has_value());
    auto mutated = bytes;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        SCOPED_TRACE(i);
        const auto prefix = std::span<const std::uint8_t>(bytes).first(i);
        EXPECT_FALSE(LoadParticleBake(prefix, kFile).system.has_value());
        mutated.at(i) ^= 1;
        EXPECT_FALSE(LoadParticleBake(mutated, kFile).system.has_value());
        mutated.at(i) ^= 1;
    }
    mutated.at(4) = 2;
    Rejected(LoadParticleBake(mutated, kFile), "unsupported_version", "");
    mutated = bytes;
    std::fill_n(mutated.begin() + 76, 4, static_cast<std::uint8_t>(255));
    Rejected(LoadParticleBake(mutated, kFile), "bake_bounds", "");
    mutated = bytes;
    mutated.at(92) ^= 1;
    Rejected(LoadParticleBake(mutated, kFile), "bake_digest", "");
    mutated = bytes;
    mutated.at(Word(bytes, 80)) ^= 1;
    Rejected(LoadParticleBake(mutated, kFile), "bake_tables", "");
    mutated = bytes;
    mutated.push_back(0);
    Rejected(LoadParticleBake(mutated, kFile), "bake_bounds", "");
}

} // namespace
