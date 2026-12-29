// Entity components that a package declares as data.
#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/core/DeclaredComponent.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/net/ComponentReplication.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/SessionModule.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Luminumbra::ComponentBlock;
using Luminumbra::ComponentCodec;
using Luminumbra::ComponentDeclaration;
using Luminumbra::ComponentRegistry;
using Luminumbra::ComponentResult;
using Luminumbra::ComponentScope;
using Luminumbra::DeclaredComponent;
using Luminumbra::DeclaredFieldType;
using Luminumbra::world::GameSession;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
using Luminumbra::world::SessionModule;
using Luminumbra::world::SessionModuleResult;
using Row = DeclaredComponent::Row;

constexpr std::string_view kFire = R"({
  "schema": "luminumbra.component.v1",
  "id": "camp.fire",
  "version": 1,
  "required": true,
  "max_entities": 3,
  "fields": [
    {"name": "lit", "type": "boolean", "default": true},
    {"name": "heat", "type": "integer", "min": -40, "max": 1000, "default": 20},
    {"name": "fuel", "type": "fixed", "scale": 1000, "min": 0, "max": 60000, "default": 1500}
  ]
})";

// kFire with one part replaced.
std::string Fire(std::string_view from, std::string_view to) {
    std::string text(kFire);
    const auto at = text.find(from);
    if (at == std::string::npos)
        throw std::logic_error("the fixture has no " + std::string(from));
    return text.replace(at, from.size(), to);
}

ComponentDeclaration Declared(std::string_view json) {
    std::string error;
    auto declaration = ComponentDeclaration::Parse(json, error);
    if (!declaration)
        throw std::runtime_error(error);
    return *std::move(declaration);
}

ComponentRegistry Registry(DeclaredComponent& component) {
    ComponentRegistry registry;
    const std::vector codecs{component.Codec()};
    EXPECT_EQ(registry.Add(codecs), ComponentResult::Ok);
    return registry;
}

std::string Bytes(const ComponentRegistry& registry) {
    const entt::registry entities;
    std::string bytes, error;
    EXPECT_TRUE(registry.Encode(entities, ComponentScope::All, bytes, error)) << error;
    return bytes;
}

TEST(DeclaredComponentTest, ReadsFieldsLimitsAndDefaults) {
    const auto fire = Declared(kFire);
    EXPECT_EQ(fire.id(), "camp.fire");
    EXPECT_TRUE(fire.required());
    EXPECT_EQ(fire.max_entities(), 3u);
    ASSERT_EQ(fire.fields().size(), 3u);
    EXPECT_EQ(fire.fields()[0],
              (Luminumbra::DeclaredField{"lit", DeclaredFieldType::Boolean, 0, 1, 1, 1}));
    EXPECT_EQ(fire.fields()[1],
              (Luminumbra::DeclaredField{"heat", DeclaredFieldType::Integer, -40, 1000, 20, 1}));
    EXPECT_EQ(fire.fields()[2],
              (Luminumbra::DeclaredField{"fuel", DeclaredFieldType::Fixed, 0, 60000, 1500, 1000}));
    EXPECT_EQ(fire.FieldIndex("fuel"), 2u);
    EXPECT_FALSE(fire.FieldIndex("smoke"));
    EXPECT_EQ(fire.record_bytes(), 1u + 2u + 2u);
    EXPECT_EQ(fire.max_encoded_bytes(), 3u * (12u + 5u));

    const auto marker = Declared(R"({"schema": "luminumbra.component.v1", "id": "camp.owned",
        "version": 1, "required": false, "max_entities": 65536, "fields": []})");
    EXPECT_FALSE(marker.required());
    EXPECT_EQ(marker.record_bytes(), 0u);
}

TEST(DeclaredComponentTest, RefusesMalformedDeclarations) {
    const auto refuse = [](const std::string& json, std::string_view reason) {
        SCOPED_TRACE(reason);
        std::string error;
        EXPECT_FALSE(ComponentDeclaration::Parse(json, error));
        EXPECT_NE(error.find(reason), std::string::npos) << error;
    };
    refuse("", "parse error");
    refuse("[]", "must be an object");
    refuse(std::string(kFire) + "x", "parse error");
    refuse(std::string(ComponentDeclaration::kMaxSourceBytes + 1, ' '), "larger than");
    refuse(std::string(1000, '['), "nested too deeply");
    refuse(Fire("component.v1", "component.v2"), "'schema'");
    refuse(Fire("\"version\": 1,", ""), "has no 'version'");
    refuse(Fire("\"version\": 1,", "\"version\": 1, \"version\": 1,"), "repeated key 'version'");
    refuse(Fire("\"version\": 1,", "\"version\": 1, \"note\": 1,"), "unknown key 'note'");
    refuse(Fire("\"version\": 1", "\"version\": 0"), "'version' must be an integer from 1");
    refuse(Fire("camp.fire", "Camp Fire"), "'id'");
    refuse(Fire("camp.fire", std::string(ComponentCodec::kMaxIdBytes + 1, 'a')), "'id'");
    refuse(Fire("\"required\": true", "\"required\": 1"), "true or false");
    refuse(Fire("\"max_entities\": 3", "\"max_entities\": 65537"), "from 1 to 65536");

    refuse(Fire("\"lit\"", "\"Lit\""), "field 1: 'name'");
    refuse(Fire("\"heat\"", "\"lit\""), "field 2: repeats the name 'lit'");
    refuse(Fire("\"boolean\"", "\"float\""), "field 1: 'type'");
    refuse(Fire("\"default\": true", "\"default\": 1"), "true or false");
    refuse(Fire("\"max\": 1000", "\"max\": -41"), "'max' must be an integer from -40");
    refuse(Fire("\"default\": 20", "\"default\": 1001"), "'default' must be an integer from -40");
    refuse(Fire("\"default\": 20", "\"default\": 20.0"), "'default' must be an integer");
    refuse(Fire("\"scale\": 1000,", ""), "has no 'scale'");
    refuse(Fire("\"min\": -40", "\"scale\": 10, \"min\": -40"), "unknown key 'scale'");
    // A script could not hold these exactly, and the last one does not fit 64 signed bits.
    refuse(Fire("\"max\": 1000", "\"max\": 9007199254740992"), "'max'");
    refuse(Fire("\"max\": 1000", "\"max\": 18446744073709551615"), "'max'");

    std::string fields;
    for (std::size_t i = 0; i <= ComponentDeclaration::kMaxFields; ++i)
        fields += (i ? ", " : "") + ("{\"name\": \"f" + std::to_string(i)) +
                  "\", \"type\": \"boolean\", \"default\": false}";
    const std::string head = R"({"schema": "luminumbra.component.v1", "id": "a", "version": 1,
        "required": true, "max_entities": 1, "fields": [)";
    refuse(head + fields + "]}", "at most 64");
}

TEST(DeclaredComponentTest, RefusesADeclarationThatCouldOutgrowASave) {
    const auto wide = [](std::size_t entities) {
        std::string json = R"({"schema": "luminumbra.component.v1", "id": "a", "version": 1,
            "required": true, "max_entities": )" +
                           std::to_string(entities) + ", \"fields\": [";
        for (int i = 0; i < 32; ++i)
            json += (i ? ", " : "") + ("{\"name\": \"f" + std::to_string(i)) +
                    "\", \"type\": \"integer\", \"min\": -9007199254740991, "
                    "\"max\": 9007199254740991, \"default\": 0}";
        return json + "]}";
    };
    std::string error;
    EXPECT_FALSE(ComponentDeclaration::Parse(wide(65536), error));
    EXPECT_NE(error.find("max_entities"), std::string::npos) << error;

    // The largest accepted declaration still encodes when it is full.
    const auto row = 12u + Declared(wide(1)).record_bytes();
    const auto most = (ComponentRegistry::kMaxBytes - 256) / row;
    EXPECT_FALSE(ComponentDeclaration::Parse(wide(most + 1), error));
    DeclaredComponent component(Declared(wide(most)));
    for (std::uint64_t entity = 1; entity <= most; ++entity)
        ASSERT_TRUE(component.Add(entity));
    EXPECT_GT(Bytes(Registry(component)).size(), component.declaration().max_encoded_bytes());
}

TEST(DeclaredComponentTest, ChangesAreCheckedAndAllOrNothing) {
    DeclaredComponent fire(Declared(kFire));
    EXPECT_FALSE(fire.Add(0));
    EXPECT_FALSE(fire.Set(9, 1, 5));
    ASSERT_TRUE(fire.Add(9));
    EXPECT_EQ(fire.rows().at(9), (Row{1, 20, 1500}));
    ASSERT_TRUE(fire.Set(9, 1, -40));
    ASSERT_TRUE(fire.Set(9, 1, 1000));
    EXPECT_FALSE(fire.Set(9, 1, 1001));
    EXPECT_FALSE(fire.Set(9, 1, -41));
    EXPECT_FALSE(fire.Set(9, 0, 2));
    EXPECT_FALSE(fire.Set(9, 3, 0));
    EXPECT_FALSE(fire.Add(9)) << "Values must not go back to the defaults";
    EXPECT_EQ(fire.rows().at(9), (Row{1, 1000, 1500}));

    ASSERT_TRUE(fire.Add(2));
    ASSERT_TRUE(fire.Add(5));
    EXPECT_FALSE(fire.Add(6)) << "max_entities is 3";
    ASSERT_TRUE(fire.Remove(2));
    EXPECT_FALSE(fire.Remove(2));
    EXPECT_TRUE(fire.Add(6));
}

TEST(DeclaredComponentTest, ForgetsAnEntityThatIsGone) {
    DeclaredComponent fire(Declared(kFire));
    ASSERT_TRUE(fire.Add(2));
    ASSERT_TRUE(fire.Add(9));
    const auto registry = Registry(fire);
    registry.Forget(9);
    registry.Forget(9);
    ASSERT_EQ(fire.rows().size(), 1u);
    EXPECT_TRUE(fire.rows().contains(2));
}

TEST(DeclaredComponentTest, BytesArePinnedAndRoundTrip) {
    DeclaredComponent fire(Declared(kFire));
    ASSERT_TRUE(fire.Add(7));
    ASSERT_TRUE(fire.Add(2));
    ASSERT_TRUE(fire.Set(7, 0, 0));
    ASSERT_TRUE(fire.Set(7, 1, 1000));
    const auto registry = Registry(fire);
    const auto bytes = Bytes(registry);
    std::string error;
    std::vector<ComponentBlock> blocks;
    ASSERT_TRUE(Luminumbra::DecodeComponentBlocks(bytes, blocks, error)) << error;
    ASSERT_EQ(blocks.size(), 1u);
    ASSERT_EQ(blocks[0].records.size(), 2u);
    // Entity 2: lit, 20 - -40 = 60, 1500. Entity 7: not lit, 1000 - -40 = 1040, 1500.
    EXPECT_EQ(blocks[0].records[0].entity, 2u);
    EXPECT_EQ(blocks[0].records[0].bytes, std::string("\x01\x3c\x00\xdc\x05", 5));
    EXPECT_EQ(blocks[0].records[1].entity, 7u);
    EXPECT_EQ(blocks[0].records[1].bytes, std::string("\x00\x10\x04\xdc\x05", 5));

    DeclaredComponent other(Declared(kFire));
    ASSERT_TRUE(other.Add(1));
    const auto reader = Registry(other);
    ASSERT_TRUE(reader.Admit(blocks, error)) << error;
    entt::registry entities;
    reader.Restore(entities, blocks);
    EXPECT_EQ(other.rows(), fire.rows());
    EXPECT_EQ(Bytes(reader), bytes);
    reader.Restore(entities, {});
    EXPECT_TRUE(other.rows().empty());
}

TEST(DeclaredComponentTest, RefusesRecordsOutsideTheDeclaration) {
    DeclaredComponent fire(Declared(kFire));
    ASSERT_TRUE(fire.Add(4));
    const auto registry = Registry(fire);
    const auto version = fire.declaration().codec_version();
    const auto refuse = [&](std::vector<Luminumbra::ComponentRecord> records,
                            std::string_view reason) {
        SCOPED_TRACE(reason);
        std::string error;
        std::vector<ComponentBlock> blocks{{"camp.fire", version, true, std::move(records)}};
        EXPECT_FALSE(registry.Admit(blocks, error));
        EXPECT_NE(error.find(reason), std::string::npos) << error;
    };
    const std::string good("\x01\x10\x04\xdc\x05", 5);
    refuse({{1, good.substr(0, 4)}}, "entity 1 has a record of the wrong size");
    refuse({{1, good}, {2, good + '\0'}}, "entity 2 has a record of the wrong size");
    refuse({{1, std::string("\x02\x10\x04\xdc\x05", 5)}}, "'lit' out of range");
    refuse({{1, std::string("\x01\x11\x04\xdc\x05", 5)}}, "'heat' out of range");
    refuse({{1, good}, {2, good}, {3, good}, {4, good}}, "more than 3 entities");
    EXPECT_EQ(fire.rows().size(), 1u);
}

TEST(DeclaredComponentTest, TheVersionFollowsTheMeaningOnly) {
    const auto version = Declared(kFire).codec_version();
    // Peers on every platform must compute this one.
    EXPECT_EQ(version, 4082466250u);
    std::string packed;
    for (const char value : kFire)
        if (value != ' ' && value != '\n')
            packed += value;
    EXPECT_EQ(Declared(packed).codec_version(), version);
    EXPECT_EQ(Declared(Fire("\"name\": \"lit\", \"type\": \"boolean\"",
                            "\"type\": \"boolean\", \"name\": \"lit\""))
                  .codec_version(),
              version);
    for (const auto& [from, to] : std::vector<std::pair<std::string_view, std::string_view>>{
             {"camp.fire", "camp.fira"},
             {"\"version\": 1", "\"version\": 2"},
             {"\"required\": true", "\"required\": false"},
             {"\"max_entities\": 3", "\"max_entities\": 4"},
             {"\"heat\"", "\"warm\""},
             {"\"min\": -40", "\"min\": -39"},
             {"\"max\": 1000", "\"max\": 1001"},
             {"\"default\": 20", "\"default\": 21"},
             {"\"default\": true", "\"default\": false"},
             {"\"scale\": 1000", "\"scale\": 100"}}) {
        EXPECT_NE(Declared(Fire(from, to)).codec_version(), version) << to;
    }
}

TEST(DeclaredComponentTest, ACodecHasExactlyOneValidator) {
    DeclaredComponent fire(Declared(kFire));
    ComponentRegistry registry;
    std::vector codecs{fire.Codec()};
    codecs[0].validate = [](std::span<const Luminumbra::ComponentRecord>, std::string&) {
        return true;
    };
    EXPECT_EQ(registry.Add(codecs), ComponentResult::Invalid);
    codecs[0].validate = nullptr;
    codecs[0].validate_with_state = nullptr;
    EXPECT_EQ(registry.Add(codecs), ComponentResult::Invalid);
}

TEST(DeclaredComponentReplicationTest, ClientsReceiveValuesAndRefuseAnotherDeclaration) {
    namespace N = Luminumbra::Net;
    DeclaredComponent fire(Declared(kFire));
    DeclaredComponent received(Declared(kFire));
    DeclaredComponent hotter(Declared(Fire("\"max\": 1000", "\"max\": 1001")));
    const auto server_registry = Registry(fire);
    const auto client_registry = Registry(received);

    N::ReplicationServer server;
    auto link = N::MakeLoopbackPair();
    auto other_link = N::MakeLoopbackPair();
    server.AddClient(1, link.first.get());
    N::ReplicationClient client(1, link.second.get());
    client.components().SetRegistry(client_registry);

    const entt::registry entities;
    std::uint64_t tick = 0;
    const auto send = [&] {
        std::string error;
        EXPECT_GT(server.BroadcastComponents(++tick, server_registry, entities, error), 0u);
        EXPECT_TRUE(error.empty()) << error;
        client.PumpInbound();
        EXPECT_TRUE(client.components().error().empty()) << client.components().error();
        entt::registry local;
        client_registry.Restore(
            local, client.components().blocks(), Luminumbra::ComponentScope::Required);
    };
    ASSERT_TRUE(fire.Add(7));
    ASSERT_TRUE(fire.Add(8));
    ASSERT_TRUE(fire.Set(7, 1, -40));
    send();
    EXPECT_EQ(received.rows(), fire.rows());
    ASSERT_TRUE(fire.Remove(8));
    ASSERT_TRUE(fire.Set(7, 2, 60000));
    send();
    EXPECT_EQ(received.rows(), fire.rows());

    // Every value would fit this range, but they were made under other rules.
    server.AddClient(2, other_link.first.get());
    N::ReplicationClient other(2, other_link.second.get());
    other.components().SetRegistry(Registry(hotter));
    std::string error;
    (void)server.BroadcastComponents(++tick, server_registry, entities, error);
    other.PumpInbound();
    EXPECT_FALSE(other.components().error().empty());
    EXPECT_TRUE(other.components().blocks().empty());
}

class DeclaredComponentSessionTest : public ::testing::Test {
protected:
    void SetUp() override {
        m_jobs.startup(1);
    }
    std::unique_ptr<GameSession> Session(DeclaredComponent& component, bool persistent) {
        auto session = std::make_unique<GameSession>(
            Luminumbra::world::OwnerContinuationOptions{.owner_continuation = !persistent});
        session->SetRootPath(m_root.root_string());
        session->SetJobSystem(&m_jobs);
        session->SetActiveRegionsEnabled(true);
        session->SetAetherStateEnabled(!persistent);
        session->SetWeatherRainEnabled(false);
        const bool opened = persistent
                                ? session->CreateWorld("Declared", "4242", "default")
                                : session->CreateTransientWorld("Declared", "4242", "default");
        if (!opened)
            throw std::runtime_error(session->GetWorldOpenError());
        SessionModule module;
        module.components.push_back(component.Codec());
        if (session->RegisterModule("camp", std::move(module)) != SessionModuleResult::Ok)
            throw std::runtime_error("the module was refused");
        return session;
    }

    Luminumbra::TestSupport::HeadlessRoot m_root;
    Luminumbra::JobSystem m_jobs;
};

TEST_F(DeclaredComponentSessionTest, SavesRestoreValuesAndRefuseAnotherDeclaration) {
    DeclaredComponent fire(Declared(kFire));
    const auto save = m_root.path() / "declared";
    auto session = Session(fire, true);
    ASSERT_TRUE(fire.Add(7));
    ASSERT_TRUE(fire.Set(7, 1, 640));
    const auto saved = fire.rows();
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(fire.Set(7, 1, 0));
    ASSERT_TRUE(fire.Add(8));
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(fire.rows(), saved);
    session.reset();

    // Every saved value would fit this range, but they were made under other rules.
    DeclaredComponent hotter(Declared(Fire("\"max\": 1000", "\"max\": 1001")));
    auto other = Session(hotter, true);
    ASSERT_TRUE(hotter.Add(1));
    const auto before = hotter.rows();
    EXPECT_FALSE(other->LoadWorldStateFrom(save));
    EXPECT_NE(other->GetWorldOpenError().find("camp.fire"), std::string::npos)
        << other->GetWorldOpenError();
    EXPECT_EQ(hotter.rows(), before);
}

TEST_F(DeclaredComponentSessionTest, CheckpointsRestoreValuesAndRefuseAnotherDeclaration) {
    DeclaredComponent fire(Declared(kFire));
    auto host = Session(fire, false);
    ASSERT_TRUE(fire.Add(7));
    ASSERT_TRUE(fire.Set(7, 2, 60000));
    RuntimeCheckpointReport report;
    std::string bytes;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;

    DeclaredComponent received(Declared(kFire));
    const auto world =
        RuntimeCheckpoint::Restore(bytes, Session(received, false), m_root.path(), report);
    ASSERT_TRUE(world) << report.error;
    EXPECT_EQ(received.rows(), fire.rows());

    DeclaredComponent colder(Declared(Fire("\"default\": 20", "\"default\": 0")));
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Session(colder, false), m_root.path(), report));
    EXPECT_NE(report.error.find("camp.fire"), std::string::npos) << report.error;
    EXPECT_TRUE(colder.rows().empty());
}

} // namespace
