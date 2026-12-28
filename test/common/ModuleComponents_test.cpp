// Components that a session module adds to saves, checkpoints and replication.
#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/net/ComponentReplication.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/persistence/ComponentMember.h"
#include "luminumbra_common/persistence/SaveTransaction.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/SessionModule.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace N = Luminumbra::Net;
namespace P = Luminumbra::Persistence;
using Luminumbra::ComponentBlock;
using Luminumbra::ComponentCodec;
using Luminumbra::ComponentRecord;
using Luminumbra::ComponentRegistry;
using Luminumbra::ComponentResult;
using Luminumbra::ComponentScope;
using Luminumbra::TestSupport::HeadlessRoot;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::world::GameSession;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
using Luminumbra::world::SessionModule;
using Luminumbra::world::SessionModuleResult;

// A module that keeps its values by stable identity, as the guide recommends.
using Values = std::map<std::uint64_t, std::string>;

ComponentCodec Codec(Values& values, std::string id, bool required = true) {
    ComponentCodec codec;
    codec.id = std::move(id);
    codec.version = 1;
    codec.required = required;
    codec.state = &values;
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        for (const auto& [entity, bytes] : *static_cast<const Values*>(state))
            out.push_back({entity, bytes});
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        for (const auto& record : records) {
            if (record.bytes == "bad") {
                reason = "bad value";
                return false;
            }
        }
        return true;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            auto& own = *static_cast<Values*>(state);
            own.clear();
            for (const auto& record : records)
                own.emplace(record.entity, record.bytes);
        };
    return codec;
}

SessionModule Module(std::vector<ComponentCodec> codecs) {
    SessionModule module;
    module.components = std::move(codecs);
    return module;
}

ComponentRegistry Registry(std::vector<ComponentCodec> codecs) {
    ComponentRegistry registry;
    EXPECT_EQ(registry.Add(codecs), ComponentResult::Ok);
    return registry;
}

std::map<std::string, std::string> Files(const fs::path& root) {
    std::map<std::string, std::string> files;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file())
            files[fs::relative(entry.path(), root).generic_string()] =
                ReadClockTestFile(entry.path());
    }
    return files;
}

TEST(ComponentRegistryTest, RegistrationIsAllOrNothing) {
    Values values;
    ComponentRegistry registry;
    const std::vector first{Codec(values, "camp.warmth")};
    ASSERT_EQ(registry.Add(first), ComponentResult::Ok);
    const auto before = registry;

    const std::vector repeated{Codec(values, "camp.fuel"), Codec(values, "camp.warmth")};
    EXPECT_EQ(registry.Add(repeated), ComponentResult::Duplicate);
    EXPECT_EQ(registry, before);
    const std::vector twins{Codec(values, "camp.fuel"), Codec(values, "camp.fuel")};
    EXPECT_EQ(registry.Add(twins), ComponentResult::Duplicate);
    EXPECT_EQ(registry, before);

    for (const auto* id : {"", "Camp", "camp warmth"}) {
        const std::vector bad{Codec(values, id)};
        EXPECT_EQ(registry.Add(bad), ComponentResult::Invalid) << id;
    }
    const std::vector long_id{Codec(values, std::string(ComponentCodec::kMaxIdBytes + 1, 'a'))};
    EXPECT_EQ(registry.Add(long_id), ComponentResult::Invalid);
    std::vector incomplete{Codec(values, "camp.fuel")};
    incomplete.front().version = 0;
    EXPECT_EQ(registry.Add(incomplete), ComponentResult::Invalid);
    incomplete.front().version = 1;
    incomplete.front().decode = nullptr;
    EXPECT_EQ(registry.Add(incomplete), ComponentResult::Invalid);
    EXPECT_EQ(registry, before);

    std::vector<ComponentCodec> many;
    for (std::size_t i = 0; i < ComponentRegistry::kMaxComponents; ++i)
        many.push_back(Codec(values, "many." + std::to_string(i)));
    EXPECT_EQ(registry.Add(many), ComponentResult::LimitExceeded);
    EXPECT_EQ(registry.Schema(), "camp.warmth@1 required\n");
}

TEST(ComponentRegistryTest, AnEarlierVersionIsConvertedForASavedWorldOnly) {
    Values values;
    auto codec = Codec(values, "camp.warmth");
    codec.version = 2;
    codec.previous_version = 1;
    codec.upgrade = [](std::vector<ComponentRecord>& records, std::string& reason) {
        for (auto& record : records) {
            if (record.bytes == "torn") {
                reason = "a torn record";
                return false;
            }
            record.bytes += "+";
        }
        return true;
    };
    const auto registry = Registry({codec});

    // A conversion and the version that it reads belong together, and come before the current one.
    auto no_conversion = codec;
    no_conversion.upgrade = nullptr;
    auto no_version = codec;
    no_version.previous_version = 0;
    auto not_earlier = codec;
    not_earlier.previous_version = 2;
    for (const auto& bad : {no_conversion, no_version, not_earlier}) {
        ComponentRegistry other;
        const std::vector codecs{bad};
        EXPECT_EQ(other.Add(codecs), ComponentResult::Invalid);
    }

    const auto offered = [](std::uint32_t version, std::string bytes) {
        return std::vector<ComponentBlock>{{"camp.warmth", version, true, {{1, std::move(bytes)}}}};
    };
    std::string error;
    auto live = offered(1, "a");
    EXPECT_FALSE(registry.Admit(live, error)) << "a running world needs the exact version";
    EXPECT_NE(error.find("does not match version 2"), std::string::npos) << error;
    auto saved = offered(1, "a");
    ASSERT_TRUE(registry.Admit(saved, error, true)) << error;
    EXPECT_EQ(saved.front().version, 2u);
    EXPECT_EQ(saved.front().records.front().bytes, "a+");
    auto current = offered(2, "a");
    ASSERT_TRUE(registry.Admit(current, error, true)) << error;
    EXPECT_EQ(current.front().records.front().bytes, "a") << "the current version is not converted";
    auto torn = offered(1, "torn");
    EXPECT_FALSE(registry.Admit(torn, error, true));
    EXPECT_NE(error.find("a torn record"), std::string::npos) << error;
    auto older = offered(0, "a");
    EXPECT_FALSE(registry.Admit(older, error, true)) << "only the one earlier version is read";
    auto newer = offered(3, "a");
    EXPECT_FALSE(registry.Admit(newer, error, true));
}

struct Heat {
    std::uint64_t id = 0;
    std::uint8_t degrees = 0;
};

TEST(ComponentRegistryTest, StatedSizesShareOneLimit) {
    Values values;
    ComponentRegistry registry;
    auto first = Codec(values, "camp.first");
    first.max_record_bytes = ComponentRegistry::kMaxBytes / 2;
    auto second = Codec(values, "camp.second");
    second.max_record_bytes =
        ComponentRegistry::kMaxBytes / 2 - 2 * ComponentRegistry::kEnvelopeBytes;
    ASSERT_EQ(registry.Add(std::vector{first}), ComponentResult::Ok);
    auto over = second;
    ++over.max_record_bytes;
    EXPECT_EQ(registry.Add(std::vector{over}), ComponentResult::LimitExceeded);
    over.max_record_bytes = std::numeric_limits<std::size_t>::max();
    EXPECT_EQ(registry.Add(std::vector{over}), ComponentResult::LimitExceeded);
    EXPECT_EQ(registry.Schema(), "camp.first@1 required\n");
    ASSERT_EQ(registry.Add(std::vector{second}), ComponentResult::Ok);
    EXPECT_EQ(registry.max_saved_bytes(), ComponentRegistry::kMaxBytes);
    EXPECT_EQ(registry.FirstUnsized(), nullptr);

    // Without a stated size a component still registers, as before.
    ASSERT_EQ(registry.Add(std::vector{Codec(values, "camp.third")}), ComponentResult::Ok);
    ASSERT_NE(registry.FirstUnsized(), nullptr);
    EXPECT_EQ(registry.FirstUnsized()->id, "camp.third");
}

TEST(ComponentRegistryTest, LiveEntityComponentsRoundTrip) {
    ComponentCodec codec;
    codec.id = "camp.heat";
    codec.version = 3;
    codec.encode =
        [](const void*, const entt::registry& entities, std::vector<ComponentRecord>& out) {
            for (const auto [entity, heat] : entities.view<const Heat>().each())
                out.push_back({heat.id, std::string(1, static_cast<char>(heat.degrees))});
            return true;
        };
    codec.validate = [](std::span<const ComponentRecord> records, std::string&) {
        for (const auto& record : records)
            if (record.bytes.size() != 1)
                return false;
        return true;
    };
    codec.decode = [](void*,
                      entt::registry& entities,
                      std::span<const ComponentRecord> records) noexcept {
        entities.clear<Heat>();
        for (const auto& record : records)
            entities.emplace<Heat>(entities.create(),
                                   Heat{record.entity, static_cast<std::uint8_t>(record.bytes[0])});
    };
    const auto registry = Registry({codec});

    entt::registry forward, backward;
    for (std::uint8_t id = 1; id <= 5; ++id)
        forward.emplace<Heat>(forward.create(), Heat{id, id});
    for (std::uint8_t id = 5; id >= 1; --id)
        backward.emplace<Heat>(backward.create(), Heat{id, id});
    std::string bytes, reordered, error;
    ASSERT_TRUE(registry.Encode(forward, ComponentScope::All, bytes, error)) << error;
    ASSERT_TRUE(registry.Encode(backward, ComponentScope::All, reordered, error)) << error;
    EXPECT_EQ(bytes, reordered);

    std::vector<ComponentBlock> blocks;
    ASSERT_TRUE(Luminumbra::DecodeComponentBlocks(bytes, blocks, error)) << error;
    ASSERT_TRUE(registry.Admit(blocks, error)) << error;
    entt::registry restored;
    restored.emplace<Heat>(restored.create(), Heat{99, 99});
    registry.Restore(restored, blocks);
    std::string again;
    ASSERT_TRUE(registry.Encode(restored, ComponentScope::All, again, error)) << error;
    EXPECT_EQ(again, bytes);

    // Two entities with one identity could not be told apart after a load.
    forward.emplace<Heat>(forward.create(), Heat{5, 1});
    EXPECT_FALSE(registry.Encode(forward, ComponentScope::All, again, error));
    EXPECT_EQ(again, bytes);
    entt::registry nameless;
    nameless.emplace<Heat>(nameless.create(), Heat{0, 1});
    EXPECT_FALSE(registry.Encode(nameless, ComponentScope::All, again, error));
}

TEST(ComponentRegistryTest, BytesArePinnedAndDamageIsRefused) {
    Values values{{2, "xy"}};
    const auto registry = Registry({Codec(values, "a")});
    const entt::registry entities;
    std::string bytes, error;
    ASSERT_TRUE(registry.Encode(entities, ComponentScope::All, bytes, error)) << error;
    const std::string_view body("CMP1\x01\0\x01\0\0\0\x01\0a\x01\0\0\0\x01\x01\0\0\0"
                                "\x02\0\0\0\0\0\0\0\x02\0\0\0xy",
                                36);
    ASSERT_EQ(bytes.size(), body.size() + 8);
    EXPECT_EQ(std::string_view(bytes).substr(0, body.size()), body);

    std::vector<ComponentBlock> blocks{{"kept", 1, true, {}}};
    const auto kept = blocks;
    for (std::size_t size = 1; size < bytes.size(); ++size)
        EXPECT_FALSE(Luminumbra::DecodeComponentBlocks(bytes.substr(0, size), blocks, error));
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        auto damaged = bytes;
        damaged[i] = static_cast<char>(damaged[i] ^ 0x20);
        EXPECT_FALSE(Luminumbra::DecodeComponentBlocks(damaged, blocks, error)) << i;
    }
    EXPECT_FALSE(Luminumbra::DecodeComponentBlocks(bytes + "x", blocks, error));
    EXPECT_EQ(blocks, kept);

    values.clear();
    ASSERT_TRUE(registry.Encode(entities, ComponentScope::All, bytes, error)) << error;
    EXPECT_TRUE(bytes.empty());
}

TEST(ComponentRegistryTest, AdmissionRefusesRequiredAndDropsOptional) {
    Values values;
    const auto registry = Registry({Codec(values, "camp.warmth")});
    std::string error;
    const auto admit = [&](ComponentBlock block) {
        std::vector blocks{std::move(block)};
        error.clear();
        const bool ok = registry.Admit(blocks, error);
        return std::pair{ok, blocks.size()};
    };
    using Outcome = std::pair<bool, std::size_t>;
    EXPECT_EQ(admit({"camp.warmth", 1, true, {{1, "a"}}}), Outcome(true, 1));
    EXPECT_EQ(admit({"camp.gone", 1, false, {{1, "a"}}}), Outcome(true, 0));
    EXPECT_FALSE(admit({"camp.gone", 1, true, {{1, "a"}}}).first);
    EXPECT_NE(error.find("camp.gone"), std::string::npos);
    EXPECT_FALSE(admit({"camp.warmth", 2, true, {{1, "a"}}}).first);
    EXPECT_NE(error.find("version 2"), std::string::npos);
    // Required here is enough, whatever the writer said.
    EXPECT_FALSE(admit({"camp.warmth", 2, false, {{1, "a"}}}).first);
    EXPECT_FALSE(admit({"camp.warmth", 1, true, {{1, "bad"}}}).first);
    EXPECT_NE(error.find("bad value"), std::string::npos);
}

class ModuleComponentTest : public ::testing::Test {
protected:
    void SetUp() override {
        m_jobs.startup(1);
    }
    std::unique_ptr<GameSession> Session(bool persistent = true) {
        auto session = std::make_unique<GameSession>(
            Luminumbra::world::OwnerContinuationOptions{.owner_continuation = !persistent});
        session->SetRootPath(m_root.root_string());
        session->SetJobSystem(&m_jobs);
        session->SetActiveRegionsEnabled(true);
        session->SetAetherStateEnabled(!persistent);
        session->SetWeatherRainEnabled(false);
        const bool opened = persistent
                                ? session->CreateWorld("Components", "4242", "default")
                                : session->CreateTransientWorld("Components", "4242", "default");
        if (!opened)
            throw std::runtime_error(session->GetWorldOpenError());
        return session;
    }
    static std::string Hash(GameSession& session) {
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        return result.capture ? result.capture->composite : std::string{};
    }

    HeadlessRoot m_root;
    Luminumbra::JobSystem m_jobs;
};

TEST_F(ModuleComponentTest, SessionRefusesDuplicateAndInvalidComponents) {
    GameSession session;
    Values values;
    ASSERT_EQ(session.RegisterModule("camp", Module({Codec(values, "camp.warmth")})),
              SessionModuleResult::Ok);
    EXPECT_EQ(session.RegisterModule(
                  "other", Module({Codec(values, "other.fuel"), Codec(values, "camp.warmth")})),
              SessionModuleResult::DuplicateComponent);
    EXPECT_EQ(session.RegisterModule("other", Module({Codec(values, "Not Valid")})),
              SessionModuleResult::InvalidComponent);
    EXPECT_EQ(session.RegisteredComponents().Schema(), "camp.warmth@1 required\n");

    {
        // A worker that prepares a world can still call the codec, so it must stay loaded.
        const auto preparing = session.CaptureWorldPreparationOptions();
        EXPECT_EQ(session.UnregisterModule("camp"), SessionModuleResult::Busy);
        EXPECT_FALSE(session.RegisteredComponents().empty());
    }
    ASSERT_EQ(session.UnregisterModule("camp"), SessionModuleResult::Ok);
    EXPECT_TRUE(session.RegisteredComponents().empty());
    EXPECT_EQ(session.RegisterModule("other", Module({Codec(values, "camp.warmth")})),
              SessionModuleResult::Ok);
}

TEST_F(ModuleComponentTest, SavesCarryValuesAndNewWorldsStartWithout) {
    ASSERT_TRUE(P::member_path_allowed(P::kComponentStatePath));
    Values warmth{{7, "warm"}, {9, "hot"}};
    Values notes{{7, "seen"}};
    const Values saved_warmth = warmth;
    const Values saved_notes = notes;
    const auto module = [&] {
        return Module({Codec(warmth, "camp.warmth"), Codec(notes, "camp.notes", false)});
    };
    const auto save = m_root.path() / "populated";
    auto session = Session();
    const auto empty_hash = Hash(*session);
    ASSERT_EQ(session->RegisterModule("camp", module()), SessionModuleResult::Ok);
    const auto hash = Hash(*session);
    EXPECT_NE(hash, empty_hash);
    notes[7] = "changed";
    EXPECT_EQ(Hash(*session), hash) << "Optional values are not authority";
    notes = saved_notes;
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    EXPECT_TRUE(fs::exists(save / P::kComponentStatePath));
    EXPECT_TRUE(P::WorldSaveService::validate_save(save));

    warmth = {{7, "cold"}};
    notes.clear();
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(warmth, saved_warmth);
    EXPECT_EQ(notes, saved_notes);
    EXPECT_EQ(Hash(*session), hash);

    ASSERT_TRUE(session->CreateWorld("Second", "4243", "default"));
    EXPECT_TRUE(warmth.empty());
    EXPECT_TRUE(notes.empty());
    // An empty world written over the save must not keep the old values.
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(fs::exists(save / P::kComponentStatePath));
}

TEST_F(ModuleComponentTest, UnknownRequiredComponentLeavesWorldAndSaveUntouched) {
    Values warmth{{7, "warm"}};
    const auto save = m_root.path() / "required";
    {
        auto writer = Session();
        ASSERT_EQ(writer->RegisterModule("camp", Module({Codec(warmth, "camp.warmth")})),
                  SessionModuleResult::Ok);
        ASSERT_TRUE(writer->SaveWorldStateTo(save, nullptr, true));
    }
    const auto files = Files(save);
    ASSERT_TRUE(files.contains(P::kComponentStatePath));

    Values fuel{{1, "logs"}};
    const Values before = fuel;
    const auto expect_refused = [&](const std::vector<ComponentCodec>& codecs, const char* reason) {
        SCOPED_TRACE(reason);
        auto session = Session();
        ASSERT_EQ(session->RegisterModule("reader", Module(codecs)), SessionModuleResult::Ok);
        fuel = before;
        Luminumbra::TestSupport::ClockTestPlant(session->GetRegistry(), {8, 20, 8});
        const auto hash = Hash(*session);
        ASSERT_FALSE(hash.empty());
        EXPECT_FALSE(session->LoadWorldStateFrom(save));
        EXPECT_NE(session->GetWorldOpenError().find(reason), std::string::npos)
            << session->GetWorldOpenError();
        EXPECT_EQ(Hash(*session), hash);
        EXPECT_EQ(fuel, before);
        // Writing this session over the save would lose the values it cannot read.
        EXPECT_FALSE(session->SaveWorldStateTo(save, nullptr, true));
        EXPECT_EQ(Files(save), files);
    };
    expect_refused({Codec(fuel, "camp.fuel")}, "camp.warmth");
    auto newer = Codec(fuel, "camp.warmth");
    newer.version = 2;
    expect_refused({newer}, "does not match version 2");
    auto picky = Codec(fuel, "camp.warmth");
    picky.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        reason = "too warm";
        return records.empty() || records.front().bytes != "warm";
    };
    expect_refused({picky}, "too warm");
}

TEST_F(ModuleComponentTest, UnknownOptionalComponentIsDropped) {
    Values notes{{7, "seen"}};
    const auto save = m_root.path() / "optional";
    auto session = Session();
    const auto hash = Hash(*session);
    ASSERT_EQ(session->RegisterModule("camp", Module({Codec(notes, "camp.notes", false)})),
              SessionModuleResult::Ok);
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_EQ(session->UnregisterModule("camp"), SessionModuleResult::Ok);
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(Hash(*session), hash);
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(fs::exists(save / P::kComponentStatePath));
}

TEST_F(ModuleComponentTest, WorldsWithoutValuesKeepTheirBytes) {
    auto session = Session();
    const auto hash = Hash(*session);
    ASSERT_TRUE(session->SaveWorldStateTo(m_root.path() / "first", nullptr, true));
    ASSERT_TRUE(session->SaveWorldStateTo(m_root.path() / "second", nullptr, true));
    Values values;
    ASSERT_EQ(session->RegisterModule("camp", Module({Codec(values, "camp.warmth")})),
              SessionModuleResult::Ok);
    EXPECT_EQ(Hash(*session), hash);
    ASSERT_TRUE(session->SaveWorldStateTo(m_root.path() / "registered", nullptr, true));

    const auto first = Files(m_root.path() / "first");
    const auto second = Files(m_root.path() / "second");
    const auto registered = Files(m_root.path() / "registered");
    ASSERT_EQ(registered.size(), first.size());
    std::size_t compared = 0;
    for (const auto& [path, bytes] : first) {
        ASSERT_TRUE(registered.contains(path)) << path;
        // Two plain saves can differ in a time stamp; everything else must match.
        if (second.at(path) != bytes)
            continue;
        EXPECT_EQ(registered.at(path), bytes) << path;
        ++compared;
    }
    EXPECT_GT(compared, 0u);
    EXPECT_FALSE(registered.contains(P::kComponentStatePath));
}

TEST_F(ModuleComponentTest, ValuesLeaveWithTheirEntity) {
    using Identity = Luminumbra::Components::SimulationIdentityComponent;
    Values warmth, plain;
    auto codec = Codec(warmth, "camp.warmth");
    codec.forget = [](void* state, std::uint64_t entity) noexcept {
        static_cast<Values*>(state)->erase(entity);
    };
    auto session = Session();
    // Without the callback a module keeps the value, as before.
    ASSERT_EQ(session->RegisterModule("camp", Module({codec, Codec(plain, "camp.plain")})),
              SessionModuleResult::Ok);
    auto& entities = session->GetRegistry();
    const auto kept = Luminumbra::TestSupport::ClockTestPlant(entities, {8, 20, 8});
    const auto felled = Luminumbra::TestSupport::ClockTestPlant(entities, {9, 20, 8});
    const auto kept_id = entities.get<Identity>(kept).id;
    const auto felled_id = entities.get<Identity>(felled).id;
    const auto object = session->SpawnGroundObject(7, 5200, 0, -1500, 3, 0);
    ASSERT_NE(object, 0u);
    warmth = {{kept_id, "warm"}, {felled_id, "hot"}, {object, "ember"}};
    plain = warmth;

    entities.destroy(felled);
    EXPECT_EQ(warmth, (Values{{kept_id, "warm"}, {object, "ember"}}));
    for (int tick = 0; tick < 3; ++tick) {
        EXPECT_TRUE(warmth.contains(object));
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(session->GetRegionSchedulerFault());
    }
    ASSERT_TRUE(session->GetGroundObjects().objects().empty());
    EXPECT_EQ(warmth, (Values{{kept_id, "warm"}}));
    EXPECT_EQ(plain.size(), 3u);

    // Closing the session is not the end of its entities.
    session.reset();
    EXPECT_EQ(warmth.size(), 1u);
}

TEST_F(ModuleComponentTest, CheckpointsCarryValuesAndRefuseAnotherSchema) {
    Values warmth{{7, "warm"}};
    auto host = Session(false);
    RuntimeCheckpointReport report;
    std::string plain, bytes, again;
    auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(plain, report)) << report.error;

    ASSERT_EQ(host->RegisterModule("camp", Module({Codec(warmth, "camp.warmth")})),
              SessionModuleResult::Ok);
    const auto hash = Hash(*host);
    frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    EXPECT_EQ(report.authority_hash, hash);

    ASSERT_EQ(host->UnregisterModule("camp"), SessionModuleResult::Ok);
    frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(again, report)) << report.error;
    EXPECT_EQ(again, plain);

    Values received;
    auto receiver = Session(false);
    ASSERT_EQ(receiver->RegisterModule("camp", Module({Codec(received, "camp.warmth")})),
              SessionModuleResult::Ok);
    const auto world =
        RuntimeCheckpoint::Restore(bytes, std::move(receiver), m_root.path(), report);
    ASSERT_TRUE(world) << report.error;
    EXPECT_EQ(received, warmth);
    EXPECT_EQ(Hash(world->session()), hash);

    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Session(false), m_root.path(), report));
    EXPECT_EQ(report.error,
              "Checkpoint components differ: 'camp.warmth' (version 1, required) is not "
              "registered here");
    receiver = Session(false);
    auto newer = Codec(received, "camp.warmth");
    newer.version = 2;
    ASSERT_EQ(receiver->RegisterModule("camp", Module({newer})), SessionModuleResult::Ok);
    received = {{1, "own"}};
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, std::move(receiver), m_root.path(), report));
    EXPECT_EQ(received, (Values{{1, "own"}}));
    EXPECT_EQ(report.error,
              "Checkpoint components differ: 'camp.warmth' is version 1, required in the "
              "checkpoint and version 2, required here");
}

TEST_F(ModuleComponentTest, CheckpointNamesAnOptionalComponentThatOneSideLacks) {
    Values note{{7, "note"}}, own;
    auto host = Session(false);
    RuntimeCheckpointReport report;
    std::string plain, bytes;
    auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(plain, report)) << report.error;
    ASSERT_EQ(host->RegisterModule("notes", Module({Codec(note, "notes.text", false)})),
              SessionModuleResult::Ok);
    frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;

    // Missing on the receiver, on the sender, and a different one on each side.
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Session(false), m_root.path(), report));
    EXPECT_EQ(report.error,
              "Checkpoint components differ: 'notes.text' (version 1, optional) is not "
              "registered here");
    auto receiver = Session(false);
    ASSERT_EQ(receiver->RegisterModule("marks", Module({Codec(own, "marks.pins", false)})),
              SessionModuleResult::Ok);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(plain, std::move(receiver), m_root.path(), report));
    EXPECT_EQ(report.error,
              "Checkpoint components differ: 'marks.pins' (version 1, optional) is not in the "
              "checkpoint");
    receiver = Session(false);
    ASSERT_EQ(receiver->RegisterModule("marks", Module({Codec(own, "marks.pins", false)})),
              SessionModuleResult::Ok);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, std::move(receiver), m_root.path(), report));
    EXPECT_EQ(report.error,
              "Checkpoint components differ: 'notes.text' (version 1, optional) is not "
              "registered here, 'marks.pins' (version 1, optional) is not in the checkpoint");
    EXPECT_TRUE(own.empty());
}

struct Peer {
    std::unique_ptr<N::LoopbackTransport> server_end, client_end;
    std::unique_ptr<N::ReplicationClient> client;

    Peer(N::ReplicationServer& server, std::uint32_t id, ComponentRegistry registry) {
        auto pair = N::MakeLoopbackPair();
        server_end = std::move(pair.first);
        client_end = std::move(pair.second);
        server.AddClient(id, server_end.get());
        client = std::make_unique<N::ReplicationClient>(id, client_end.get());
        client->components().SetRegistry(std::move(registry));
    }
};

// Red: two machines with other game tables (the race bodies) have the same fingerprint, so a
// guest joins a host whose eye heights, and so whose action ray, it computes differently; or the
// refusal says nothing of why. Green: the tables are part of the fingerprint and the refusal
// names them, with the components when those differ too.
TEST_F(ModuleComponentTest, PeersWithAnotherGameTableRefuseEachOtherByName) {
    auto host = Session(false);
    const auto bare = RuntimeCheckpoint::Fingerprint(*host);
    host->SetGameTablesDigest(0x1234abcdull);
    const auto with_table = RuntimeCheckpoint::Fingerprint(*host);
    EXPECT_NE(with_table, bare);

    auto same = Session(false);
    same->SetGameTablesDigest(0x1234abcdull);
    EXPECT_EQ(RuntimeCheckpoint::Fingerprint(*same), with_table);
    auto other = Session(false);
    other->SetGameTablesDigest(0xfeedull);
    EXPECT_NE(RuntimeCheckpoint::Fingerprint(*other), with_table);

    RuntimeCheckpointReport report;
    std::string bytes;
    auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const std::string differ = "Game data tables differ (the race bodies in "
                               "data/common/game/races.json): ";
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, std::move(other), m_root.path(), report));
    EXPECT_EQ(report.error,
              differ + "000000001234abcd in the checkpoint and 000000000000feed here");
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, Session(false), m_root.path(), report));
    EXPECT_EQ(report.error, differ + "000000001234abcd in the checkpoint and none here");

    // A table on this side only, and the components differing as well.
    Values warmth{{7, "warm"}};
    auto bare_host = Session(false);
    ASSERT_EQ(bare_host->RegisterModule("camp", Module({Codec(warmth, "camp.warmth")})),
              SessionModuleResult::Ok);
    auto bare_frozen = RuntimeCheckpoint::Capture(*bare_host, report);
    ASSERT_TRUE(bare_frozen) << report.error;
    ASSERT_TRUE(bare_frozen->Encode(bytes, report)) << report.error;
    auto receiver = Session(false);
    receiver->SetGameTablesDigest(0xfeedull);
    EXPECT_FALSE(RuntimeCheckpoint::Restore(bytes, std::move(receiver), m_root.path(), report));
    EXPECT_EQ(report.error,
              "Checkpoint components differ: 'camp.warmth' (version 1, required) is not "
              "registered here; " +
                  differ + "none in the checkpoint and 000000000000feed here");
}

TEST(ComponentReplicationTest, ClientsAndLateJoinersReachTheServerState) {
    Values warmth;
    Values notes{{1, "private"}};
    const auto server_registry =
        Registry({Codec(warmth, "camp.warmth"), Codec(notes, "camp.notes", false)});
    for (std::uint64_t entity = 1; entity <= 40; ++entity)
        warmth[entity] = std::string(20, static_cast<char>('a' + entity % 26));
    Values client_values;
    // Only the required components have to agree.
    const auto client_registry = Registry({Codec(client_values, "camp.warmth")});

    N::ReplicationServer server;
    Peer live(server, 1, client_registry);
    const entt::registry entities;
    std::string error;
    std::uint64_t tick = 0;
    const auto pump = [&](std::initializer_list<Peer*> peers, std::size_t budget) {
        std::size_t frames = 0;
        for (std::size_t sent = 1; sent != 0 && tick < 1000; frames += sent) {
            sent = server.BroadcastComponents(++tick, server_registry, entities, error, budget);
            for (auto* peer : peers)
                peer->client->PumpInbound();
        }
        EXPECT_TRUE(error.empty()) << error;
        return frames;
    };
    const auto expect_state = [&](Peer& peer) {
        EXPECT_TRUE(peer.client->components().error().empty()) << peer.client->components().error();
        entt::registry local;
        client_registry.Restore(
            local, peer.client->components().blocks(), ComponentScope::Required);
        EXPECT_EQ(client_values, warmth);
    };

    EXPECT_GT(pump({&live}, 128), 5u) << "The budget must split the first state";
    expect_state(live);
    EXPECT_EQ(live.client->components().sequence(), 1u);
    EXPECT_EQ(server.BroadcastComponents(++tick, server_registry, entities, error), 0u);

    warmth.erase(3);
    warmth[4] = "changed";
    warmth[100] = "added";
    EXPECT_EQ(pump({&live}, 64 * 1024), 1u);
    expect_state(live);

    Peer late(server, 2, client_registry);
    EXPECT_EQ(pump({&live, &late}, 64 * 1024), 1u);
    expect_state(late);

    warmth.clear();
    EXPECT_EQ(pump({&live, &late}, 64 * 1024), 2u);
    expect_state(live);
    expect_state(late);
    EXPECT_TRUE(late.client->components().blocks().empty());
}

TEST(ComponentReplicationTest, NothingIsSentWithoutRequiredComponents) {
    Values notes{{1, "private"}};
    N::ReplicationServer server;
    Peer peer(server, 1, {});
    const entt::registry entities;
    std::string error;
    EXPECT_EQ(server.BroadcastComponents(1, {}, entities, error), 0u);
    EXPECT_EQ(server.BroadcastComponents(
                  2, Registry({Codec(notes, "camp.notes", false)}), entities, error),
              0u);
    EXPECT_TRUE(error.empty());
}

TEST(ComponentReplicationTest, AClientWithAnotherSchemaAppliesNothing) {
    Values warmth{{1, "warm"}};
    const auto server_registry = Registry({Codec(warmth, "camp.warmth")});
    Values other;
    auto newer = Codec(other, "camp.warmth");
    newer.version = 2;
    for (const auto& registry : {ComponentRegistry{}, Registry({newer})}) {
        N::ReplicationServer server;
        Peer peer(server, 1, registry);
        const entt::registry entities;
        std::string error;
        for (std::uint64_t tick = 1; tick <= 3; ++tick) {
            warmth[tick] += "er";
            EXPECT_EQ(server.BroadcastComponents(tick, server_registry, entities, error), 1u);
            peer.client->PumpInbound();
        }
        EXPECT_NE(peer.client->components().error().find("camp.warmth@1"), std::string::npos);
        EXPECT_TRUE(peer.client->components().blocks().empty());
        EXPECT_EQ(peer.client->components().sequence(), 0u);
    }
}

TEST(ComponentReplicationTest, ARefusedValueKeepsTheLastGoodState) {
    Values warmth{{1, "warm"}};
    const auto server_registry = Registry({Codec(warmth, "camp.warmth")});
    Values other;
    auto picky = Codec(other, "camp.warmth");
    picky.validate = [](std::span<const ComponentRecord> records, std::string&) {
        return records.empty() || records.front().bytes == "warm";
    };
    N::ReplicationServer server;
    Peer peer(server, 1, Registry({picky}));
    const entt::registry entities;
    std::string error;
    ASSERT_EQ(server.BroadcastComponents(1, server_registry, entities, error), 1u);
    peer.client->PumpInbound();
    const auto good = peer.client->components().blocks();
    ASSERT_EQ(good.size(), 1u);
    warmth[1] = "scalding";
    ASSERT_EQ(server.BroadcastComponents(2, server_registry, entities, error), 1u);
    peer.client->PumpInbound();
    EXPECT_FALSE(peer.client->components().error().empty());
    EXPECT_EQ(peer.client->components().blocks(), good);

    // A value that the server's own codec refuses is never sent.
    warmth[1] = "bad";
    EXPECT_EQ(server.BroadcastComponents(3, server_registry, entities, error), 0u);
    EXPECT_FALSE(error.empty());
}

// One valid packet that is cut into frames of `limit` bytes.
std::vector<std::vector<std::uint8_t>> ComponentFrames(Values& values, std::size_t limit) {
    const auto registry = Registry({Codec(values, "camp.warmth")});
    auto state = std::make_shared<N::ComponentState>();
    state->schema = registry.Schema(ComponentScope::Required);
    std::string error;
    const entt::registry entities;
    EXPECT_TRUE(registry.Encode(entities, ComponentScope::Required, state->bytes, error)) << error;
    EXPECT_TRUE(Luminumbra::DecodeComponentBlocks(state->bytes, state->blocks, error)) << error;
    N::ComponentSender sender;
    sender.Update(1, state);
    std::vector<std::vector<std::uint8_t>> frames;
    for (auto frame = sender.Frame(limit); !frame.empty(); frame = sender.Frame(limit)) {
        sender.FrameSent(frame.size());
        frames.push_back(std::move(frame));
    }
    // The same values on a later tick are not sent again.
    sender.Update(2, std::make_shared<N::ComponentState>(*state));
    EXPECT_TRUE(sender.Frame(limit).empty());
    return frames;
}

TEST(ComponentReplicationTest, DamagedDataIsRefusedAndNeverApplied) {
    Values sent{{1, "warm"}, {2, "hot"}};
    Values own;
    const auto registry = Registry({Codec(own, "camp.warmth")});
    const auto whole = ComponentFrames(sent, 64 * 1024);
    ASSERT_EQ(whole.size(), 1u);
    const auto refused = [&](const std::vector<std::uint8_t>& frame) {
        N::ComponentReceiver receiver;
        receiver.SetRegistry(registry);
        receiver.Receive(frame);
        const bool latched = !receiver.error().empty();
        receiver.Receive(whole.front());
        return latched && receiver.blocks().empty() && receiver.sequence() == 0;
    };
    // Cut the frame itself, then a packet inside a well-formed frame.
    const std::vector<std::uint8_t> packet(whole.front().begin() +
                                               static_cast<std::ptrdiff_t>(N::kSliceHeaderBytes),
                                           whole.front().end());
    for (std::size_t size = 0; size < whole.front().size(); ++size) {
        SCOPED_TRACE(size);
        EXPECT_TRUE(refused(
            {whole.front().begin(), whole.front().begin() + static_cast<std::ptrdiff_t>(size)}));
    }
    for (std::size_t size = 1; size < packet.size(); ++size) {
        SCOPED_TRACE(size);
        const std::vector<std::uint8_t> cut(packet.begin(),
                                            packet.begin() + static_cast<std::ptrdiff_t>(size));
        EXPECT_TRUE(refused(N::EncodeComponentFrame(cut, 0, 64 * 1024)));
    }
    auto longer = packet;
    longer.push_back(0);
    EXPECT_TRUE(refused(N::EncodeComponentFrame(longer, 0, 64 * 1024)));
    // A length field that claims far more than arrived.
    auto huge = packet;
    std::fill_n(huge.begin() + 16, 4, std::uint8_t{0xff});
    EXPECT_TRUE(refused(N::EncodeComponentFrame(huge, 0, 64 * 1024)));
    // A last slice without a first one.
    const auto parts = ComponentFrames(sent, N::kSliceHeaderBytes + 32);
    ASSERT_GT(parts.size(), 1u);
    EXPECT_TRUE(refused(parts.back()));

    N::ComponentReceiver receiver;
    receiver.SetRegistry(registry);
    for (const auto& part : parts)
        receiver.Receive(part);
    EXPECT_TRUE(receiver.error().empty()) << receiver.error();
    EXPECT_EQ(receiver.sequence(), 1u);
}

TEST(ComponentReplicationTest, AnEndlessPacketStopsAtTheLimit) {
    constexpr std::size_t kPiece = 1024 * 1024;
    // The first piece opens a packet. The second one, repeated, never closes it.
    const std::vector<std::uint8_t> packet(3 * kPiece, 0);
    const auto first = N::EncodeComponentFrame(packet, 0, N::kSliceHeaderBytes + kPiece);
    const auto next = N::EncodeComponentFrame(packet, kPiece, N::kSliceHeaderBytes + kPiece);
    N::ComponentReceiver receiver;
    receiver.Receive(first);
    std::size_t received = kPiece;
    while (receiver.error().empty() && received <= 2 * N::kMaxComponentPacketBytes) {
        receiver.Receive(next);
        received += kPiece;
    }
    EXPECT_NE(receiver.error().find("oversized"), std::string::npos);
    EXPECT_LE(received, N::kMaxComponentPacketBytes + kPiece);
}

} // namespace
