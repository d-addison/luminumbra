// Hearths of a session: actions, catch-up, saves, checkpoints and replication.
#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/net/ComponentReplication.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/Hearths.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace N = Luminumbra::Net;
namespace P = Luminumbra::Persistence;
using Luminumbra::ComponentCodec;
using Luminumbra::ComponentRecord;
using Luminumbra::ComponentRegistry;
using Luminumbra::ComponentResult;
using Luminumbra::ComponentScope;
using Luminumbra::Components::FuelBedState;
using luminumbra::sim::FuelBedRefusal;
using Luminumbra::world::GameSession;
using Luminumbra::world::Hearth;
using Luminumbra::world::HearthRefusal;
using Luminumbra::world::HearthResult;
using Luminumbra::world::Hearths;
using Luminumbra::world::HearthWeatherSpan;
using Luminumbra::world::kWoodpileLogs;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;

constexpr std::uint64_t kSecond = 30;
constexpr std::uint64_t kMinute = 60 * kSecond;
constexpr HearthWeatherSpan kDry{};
constexpr HearthWeatherSpan kDownpour{.rain_milli = 1000};

void Pass(Hearths& hearths, std::uint64_t& tick, HearthWeatherSpan weather, std::uint64_t ticks) {
    for (std::uint64_t i = 0; i < ticks; ++i)
        hearths.AdvanceTo(++tick, [&](const glm::vec3&) { return weather; });
}

FuelBedState StateOf(const Hearths& hearths, std::uint32_t id = 1) {
    const Hearth* hearth = hearths.Find(id);
    EXPECT_NE(hearth, nullptr);
    return hearth ? Hearths::Rules().StateOf(hearth->bed) : FuelBedState::Count;
}

std::uint64_t Fuel(const Hearth& hearth) {
    std::uint64_t fuel = 0;
    for (const auto& slot : hearth.bed.slots)
        fuel += slot.log.fuel;
    for (const auto& log : hearth.pile)
        fuel += log.fuel;
    return fuel;
}

std::vector<ComponentRecord> Records(Hearths& hearths) {
    std::vector<ComponentRecord> records;
    const entt::registry entities;
    EXPECT_TRUE(hearths.Module().components.front().encode(&hearths, entities, records));
    return records;
}

// Brings hearth 1 to the state from scratch, with the given sky above it.
void Reach(Hearths& hearths, FuelBedState state) {
    std::uint64_t tick = 0;
    ASSERT_TRUE(hearths.Place({1.0f, 2.0f, 3.0f}, 1000, 3).ok());
    if (state != FuelBedState::Cold) {
        ASSERT_TRUE(hearths.Add(1).ok());
    }
    switch (state) {
        case FuelBedState::Burning:
            ASSERT_TRUE(hearths.Light(1).ok());
            Pass(hearths, tick, kDry, 5);
            break;
        case FuelBedState::Embers:
            ASSERT_TRUE(hearths.Light(1).ok());
            ASSERT_TRUE(hearths.PutOut(1).ok());
            Pass(hearths, tick, kDry, 5);
            break;
        case FuelBedState::Wet:
            Pass(hearths, tick, kDownpour, kMinute);
            break;
        case FuelBedState::BurntOut:
            ASSERT_TRUE(hearths.Light(1).ok());
            Pass(hearths, tick, kDry, 12 * kMinute); // 6 of flames, 5 of embers
            break;
        default:
            break;
    }
    ASSERT_EQ(StateOf(hearths), state);
}

constexpr FuelBedState kStates[] = {FuelBedState::Cold,
                                    FuelBedState::Laid,
                                    FuelBedState::Burning,
                                    FuelBedState::Embers,
                                    FuelBedState::Wet,
                                    FuelBedState::BurntOut};

TEST(HearthsTest, PlacingUsesTheLowestFreeIdAndRefusesABadSite) {
    Hearths hearths;
    for (std::uint32_t id = 1; id <= Hearths::kMaxHearths; ++id)
        ASSERT_EQ(hearths.Place({}, 1000, 0).id, id);
    EXPECT_EQ(hearths.Place({}, 1000, 0).refusal, HearthRefusal::TooMany);
    ASSERT_TRUE(hearths.Remove(7).ok());
    ASSERT_TRUE(hearths.Remove(3).ok());
    EXPECT_EQ(hearths.Remove(3).refusal, HearthRefusal::NoHearth);
    EXPECT_EQ(hearths.Place({}, 1001, 0).refusal, HearthRefusal::InvalidSite);
    EXPECT_EQ(hearths.Place({}, 1000, kWoodpileLogs + 1).refusal, HearthRefusal::InvalidSite);
    EXPECT_EQ(hearths.Place({0.0f, 3.0e6f, 0.0f}, 1000, 0).refusal, HearthRefusal::InvalidSite);
    EXPECT_EQ(hearths.Place({-1.25f, 0.5f, 2.0f}, 400, 2).id, 3u);
    EXPECT_EQ(hearths.Place({}, 1000, 0).id, 7u);
    EXPECT_TRUE(std::ranges::is_sorted(hearths.All(), {}, &Hearth::id));
    const Hearth& placed = *hearths.Find(3);
    EXPECT_EQ(placed.position_mm, (std::array<std::int32_t, 3>{-1250, 500, 2000}));
    EXPECT_EQ(placed.Position(), glm::vec3(-1.25f, 0.5f, 2.0f));
    EXPECT_EQ(placed.weather.sky_open_milli, 400u);
    EXPECT_EQ(placed.PileLogs(), 2u);
}

TEST(HearthsTest, ActionsMoveWoodWithoutMakingOrLosingAny) {
    Hearths hearths;
    ASSERT_TRUE(hearths.Place({}, 1000, 6).ok());
    const auto fuel = Fuel(*hearths.Find(1));
    EXPECT_EQ(hearths.Take(1).refusal, HearthRefusal::NothingToTake);
    const auto refused = [](const HearthResult& result, FuelBedRefusal bed) {
        return result.refusal == HearthRefusal::Bed && result.bed == bed;
    };
    EXPECT_TRUE(refused(hearths.Light(1), FuelBedRefusal::NoWood));
    EXPECT_TRUE(refused(hearths.PutOut(1), FuelBedRefusal::NotBurning));
    for (int i = 0; i < 4; ++i)
        ASSERT_TRUE(hearths.Add(1).ok());
    EXPECT_TRUE(refused(hearths.Add(1), FuelBedRefusal::BedFull));
    EXPECT_EQ(hearths.Find(1)->PileLogs(), 2u);
    ASSERT_TRUE(hearths.Take(1).ok());
    EXPECT_EQ(hearths.Find(1)->PileLogs(), 3u);
    EXPECT_EQ(Fuel(*hearths.Find(1)), fuel);

    ASSERT_TRUE(hearths.Light(1).ok());
    EXPECT_TRUE(refused(hearths.Light(1), FuelBedRefusal::AlreadyBurning));
    EXPECT_EQ(hearths.Take(1).refusal, HearthRefusal::NothingToTake) << "Every log is alight";
    ASSERT_TRUE(hearths.PutOut(1).ok());
    ASSERT_TRUE(hearths.Take(1).ok());
    EXPECT_EQ(Fuel(*hearths.Find(1)), fuel);
    for (const auto id : {0u, 2u, 65u}) {
        EXPECT_EQ(hearths.Add(id).refusal, HearthRefusal::NoHearth);
        EXPECT_EQ(hearths.Light(id).refusal, HearthRefusal::NoHearth);
    }
}

TEST(HearthsTest, AFullOrEmptyPileRefuses) {
    Hearths hearths;
    ASSERT_TRUE(hearths.Place({}, 1000, 1).ok());
    ASSERT_TRUE(hearths.Add(1).ok());
    EXPECT_EQ(hearths.Add(1).refusal, HearthRefusal::PileEmpty);
    // Only a restored record can hold a full pile and a laid log at once.
    auto records = Records(hearths);
    const std::string dry_log = records[0].bytes.substr(24, 8);
    for (std::size_t log = 0; log < kWoodpileLogs; ++log)
        records[0].bytes.replace(73 + 8 * log, 8, dry_log);
    const auto codec = hearths.Module().components.front();
    std::string reason;
    ASSERT_TRUE(codec.validate(records, reason)) << reason;
    entt::registry entities;
    codec.decode(&hearths, entities, records);
    ASSERT_EQ(hearths.Find(1)->PileLogs(), kWoodpileLogs);
    const auto before = Records(hearths);
    EXPECT_EQ(hearths.Take(1).refusal, HearthRefusal::PileFull);
    EXPECT_EQ(Records(hearths), before);
}

TEST(HearthsTest, TheDriestLogIsLaidFirst) {
    Hearths hearths;
    ASSERT_TRUE(hearths.Place({}, 1000, 2).ok());
    ASSERT_TRUE(hearths.Add(1).ok());
    std::uint64_t tick = 0;
    Pass(hearths, tick, kDownpour, kMinute);
    ASSERT_EQ(StateOf(hearths), FuelBedState::Wet);
    EXPECT_EQ(hearths.Find(1)->pile[0].moisture, 0u) << "The pile is covered";
    // The wet log joins the pile behind a dry one, and the dry one leaves first.
    ASSERT_TRUE(hearths.Take(1).ok());
    const auto wet = hearths.Find(1)->pile[1];
    ASSERT_GT(wet.moisture, 0u);
    ASSERT_TRUE(hearths.Add(1).ok());
    EXPECT_EQ(StateOf(hearths), FuelBedState::Laid);
    EXPECT_EQ(hearths.Find(1)->pile[0], wet);
    EXPECT_EQ(hearths.Find(1)->PileLogs(), 1u);
}

TEST(HearthsTest, SpansGiveTheSameFireHoweverTheyAreDivided) {
    // A wet log in the pile dries at two rates, so the pile must notice the fire dying.
    Hearths start;
    ASSERT_TRUE(start.Place({}, 800, 3).ok());
    std::uint64_t tick = 0;
    ASSERT_TRUE(start.Add(1).ok());
    Pass(start, tick, kDownpour, 2 * kMinute);
    ASSERT_TRUE(start.Take(1).ok());
    ASSERT_TRUE(start.Add(1).ok());
    ASSERT_TRUE(start.Light(1).ok());

    const std::vector<HearthWeatherSpan> weather{
        {0, 300, kMinute}, {300, 900, 10 * kSecond}, {1000, 100, 3 * kMinute}, {0, 0, 5 * kMinute}};
    Hearth whole = *start.Find(1);
    Hearths::Advance(whole, weather);
    EXPECT_EQ(Hearths::Rules().StateOf(whole.bed), FuelBedState::Wet);

    Hearth single = *start.Find(1);
    for (auto span : weather)
        for (auto left = std::exchange(span.ticks, 1); left > 0; --left)
            Hearths::Advance(single, std::span(&span, 1));
    EXPECT_EQ(single.bed, whole.bed);
    EXPECT_EQ(single.pile, whole.pile);
    EXPECT_GT(whole.pile[1].moisture, 0u) << "Fully dry wood could hide a wrong rate";
    EXPECT_LT(whole.pile[1].moisture, start.Find(1)->pile[1].moisture / 2);

    // The order of the weather matters, so a catch-up may not average it.
    const std::array storm_first{HearthWeatherSpan{1000, 0, 2 * kMinute},
                                 HearthWeatherSpan{0, 0, 8 * kMinute}};
    const std::array storm_last{storm_first[1], storm_first[0]};
    Hearth drowned = *start.Find(1), burnt = drowned;
    Hearths::Advance(drowned, storm_first);
    Hearths::Advance(burnt, storm_last);
    EXPECT_GT(Fuel(drowned), Fuel(burnt));
}

TEST(HearthsTest, SkippedTicksPassUnderTheOldWeather) {
    Hearths live, late;
    for (auto* hearths : {&live, &late}) {
        Reach(*hearths, FuelBedState::Burning);
        std::uint64_t tick = 5;
        Pass(*hearths, tick, kDry, 5);
    }
    std::uint64_t tick = 10;
    Pass(live, tick, kDry, 2 * kMinute);
    Pass(live, tick, kDownpour, 1);
    late.AdvanceTo(tick, [](const glm::vec3&) { return kDownpour; });
    EXPECT_EQ(Records(late), Records(live));
    EXPECT_EQ(StateOf(late), FuelBedState::Burning) << "Two minutes of that rain put it out";

    // A world that restarts its clock does not pay for the difference.
    late.AdvanceTo(1, [](const glm::vec3&) { return kDry; });
    Pass(live, tick, kDry, 1);
    EXPECT_EQ(Records(late), Records(live));
}

TEST(HearthsTest, HeavyRainNeedsAnOpenSky) {
    for (const std::uint32_t sky : {1000u, 0u}) {
        Hearths hearths;
        ASSERT_TRUE(hearths.Place({}, sky, 4).ok());
        ASSERT_TRUE(hearths.Add(1).ok());
        ASSERT_TRUE(hearths.Light(1).ok());
        std::uint64_t tick = 0;
        Pass(hearths, tick, kDownpour, 60 * kSecond);
        EXPECT_EQ(StateOf(hearths), FuelBedState::Burning);
        Pass(hearths, tick, kDownpour, 30 * kSecond);
        EXPECT_EQ(StateOf(hearths), sky == 0 ? FuelBedState::Burning : FuelBedState::Wet);
    }
}

// Regional weather with a storm cell right above the origin.
Luminumbra::Systems::WeatherSystem
Sky(Luminumbra::Systems::WeatherCategory category, float sustained, float storm) {
    namespace S = Luminumbra::Systems;
    S::WeatherSystem weather(7);
    weather.BindRegionalBackend(
        [=](const Luminumbra::Vec3&) {
            return S::WeatherSample{.category = category, .precip_intensity = sustained};
        },
        [] { return std::string(); });
    S::StormCell cell;
    cell.intensity = storm;
    cell.lifetime_ticks = 240;
    weather.PutRegionalStorm(cell);
    return weather;
}

TEST(HearthsTest, OnlySustainedRainIsHeavy) {
    using Luminumbra::Systems::WeatherCategory;
    using Luminumbra::world::HearthRain;
    const std::uint32_t heavy = Hearths::Rules().Tuning().heavy_rain_milli;
    const auto rain = [](WeatherCategory category, float sustained, float storm) {
        return HearthRain(Sky(category, sustained, storm), {});
    };
    EXPECT_EQ(rain(WeatherCategory::Rain, 0.6f, 0.0f), 600u);
    EXPECT_EQ(rain(WeatherCategory::Rain, 0.6f, 0.3f), 900u) << "A storm adds to heavy rain";
    EXPECT_EQ(rain(WeatherCategory::Rain, 0.6f, 1.0f), 1000u);
    EXPECT_EQ(rain(WeatherCategory::Rain, 0.2f, 0.1f), 300u) << "and to light rain";
    EXPECT_EQ(rain(WeatherCategory::Rain, 0.2f, 1.0f), heavy - 1);
    EXPECT_EQ(rain(WeatherCategory::Clear, 0.0f, 1.0f), heavy - 1);
    EXPECT_EQ(rain(WeatherCategory::Snow, 1.0f, 1.0f), 0u);

    // Storm after storm for ten minutes against the same minutes of steady heavy rain.
    for (const bool steady : {false, true}) {
        Hearths hearths;
        ASSERT_TRUE(hearths.Place({}, 1000, 4).ok());
        for (int i = 0; i < 4; ++i)
            ASSERT_TRUE(hearths.Add(1).ok());
        ASSERT_TRUE(hearths.Light(1).ok());
        const HearthWeatherSpan weather{.rain_milli =
                                            steady ? rain(WeatherCategory::Rain, 0.6f, 0.0f)
                                                   : rain(WeatherCategory::Rain, 0.2f, 1.0f)};
        std::uint64_t tick = 0;
        Pass(hearths, tick, weather, kMinute);
        EXPECT_EQ(StateOf(hearths), FuelBedState::Burning);
        Pass(hearths, tick, weather, kMinute / 2);
        EXPECT_EQ(StateOf(hearths), steady ? FuelBedState::Wet : FuelBedState::Burning);
        if (!steady) {
            Pass(hearths, tick, weather, 9 * kMinute);
            EXPECT_EQ(StateOf(hearths), FuelBedState::Burning);
        }
    }
}

TEST(HearthsTest, EveryStateSurvivesItsRecord) {
    for (const auto state : kStates) {
        SCOPED_TRACE(static_cast<int>(state));
        Hearths source, copy;
        ASSERT_NO_FATAL_FAILURE(Reach(source, state));
        const auto records = Records(source);
        const auto codec = copy.Module().components.front();
        std::string reason;
        ASSERT_TRUE(codec.validate(records, reason)) << reason;
        std::size_t bytes = 0;
        for (const auto& record : records)
            bytes += record.bytes.size() + ComponentCodec::kRecordOverheadBytes;
        EXPECT_LE(bytes * Hearths::kMaxHearths, codec.max_record_bytes);
        ASSERT_TRUE(copy.Place({9.0f, 9.0f, 9.0f}, 0, 8).ok());
        entt::registry entities;
        codec.decode(&copy, entities, records);
        ASSERT_EQ(copy.All().size(), 1u);
        EXPECT_EQ(copy.Find(1)->bed, source.Find(1)->bed);
        EXPECT_EQ(Records(copy), records);
        codec.decode(&copy, entities, {});
        EXPECT_TRUE(copy.All().empty());
    }
}

TEST(HearthsTest, EachFieldOfADamagedRecordIsRefused) {
    Hearths hearths;
    ASSERT_NO_FATAL_FAILURE(Reach(hearths, FuelBedState::Burning));
    const auto good = Records(hearths);
    const auto codec = hearths.Module().components.front();
    const auto accepts = [&](std::size_t at, std::initializer_list<unsigned char> bytes) {
        auto records = good;
        for (const auto byte : bytes)
            records[0].bytes.at(at++) = static_cast<char>(byte);
        std::string reason;
        const bool valid = codec.validate(records, reason);
        EXPECT_EQ(reason.empty(), valid);
        return valid;
    };
    ASSERT_EQ(good[0].bytes.size(), 137u + 159u)
        << "137 for the fire and 159 for the three places of food";
    ASSERT_TRUE(accepts(0, {}));
    for (std::size_t axis = 0; axis < 3; ++axis)
        EXPECT_FALSE(accepts(4 * axis, {0xFF, 0xFF, 0xFF, 0x7F}));
    EXPECT_FALSE(accepts(12, {0xE9, 0x03})) << "rain 1001";
    EXPECT_FALSE(accepts(16, {0xE9, 0x03})) << "sky 1001";
    EXPECT_FALSE(accepts(20, {0, 0, 0, 1})) << "wind";
    EXPECT_FALSE(accepts(24, {0xFF, 0xFF, 0xFF, 0xFF})) << "fuel";
    EXPECT_FALSE(accepts(28, {0xFF, 0xFF, 0xFF, 0xFF})) << "moisture";
    EXPECT_FALSE(accepts(32, {3})) << "no such fire";
    EXPECT_FALSE(accepts(32, {2})) << "smothered without embers";
    EXPECT_FALSE(accepts(37, {1})) << "moisture without a log";
    EXPECT_FALSE(accepts(60, {1})) << "embers under a fire";
    EXPECT_FALSE(accepts(64, {0})) << "a fire without ash";
    EXPECT_FALSE(accepts(64, {2})) << "ash is a flag";
    EXPECT_TRUE(accepts(65, {9})) << "any number of changes is possible";
    EXPECT_FALSE(accepts(73, {0, 0, 0, 0})) << "a gap in the pile";
    EXPECT_FALSE(accepts(73, {0xFF, 0xFF, 0xFF, 0xFF})) << "pile fuel";
    EXPECT_FALSE(accepts(77, {0xFF, 0xFF, 0xFF, 0xFF})) << "pile moisture";

    std::string reason;
    for (const std::uint64_t id : {std::uint64_t{0}, std::uint64_t{65}, std::uint64_t{1} << 32}) {
        auto records = good;
        records[0].entity = id;
        EXPECT_FALSE(codec.validate(records, reason)) << id;
    }
    for (const std::size_t size : {std::size_t{0}, std::size_t{136}, std::size_t{138}}) {
        auto records = good;
        records[0].bytes.resize(size);
        EXPECT_FALSE(codec.validate(records, reason)) << size;
    }
}

TEST(HearthsTest, TwoPeersAgreeAfterTenMinutesOfMixedUse) {
    Hearths host, peer, joiner;
    std::uint64_t host_tick = 0, peer_tick = 0, joiner_tick = 0;
    const auto weather = [](std::uint64_t second) {
        const auto rain = static_cast<std::uint32_t>(second % 200 < 90 ? 0 : second * 7 % 1001);
        return HearthWeatherSpan{rain, static_cast<std::uint32_t>(second * 37 % 2000), 1};
    };
    const auto act = [](Hearths& hearths, std::uint64_t second) {
        const std::uint32_t id = 1 + static_cast<std::uint32_t>(second / 5 % 2);
        switch (second / 5 % 7) {
            case 0:
            case 1:
            case 4:
                (void)hearths.Add(id);
                break;
            case 2:
            case 5:
                (void)hearths.Light(id);
                break;
            case 3:
                (void)hearths.Take(id);
                break;
            default:
                if (second % 60 == 30)
                    (void)hearths.PutOut(id);
                break;
        }
    };
    for (auto* hearths : {&host, &peer}) {
        ASSERT_TRUE(hearths->Place({}, 1000, 8).ok());
        ASSERT_TRUE(hearths->Place({5.0f, 0.0f, 0.0f}, 300, 8).ok());
    }
    for (std::uint64_t second = 0; second < 600; ++second) {
        if (second == 300) { // a late joiner starts from the record
            entt::registry entities;
            joiner.Module().components.front().decode(&joiner, entities, Records(host));
        }
        if (second % 5 == 0) {
            act(host, second);
            act(peer, second);
            if (second >= 300)
                act(joiner, second);
        }
        Pass(host, host_tick, weather(second), kSecond);
        Pass(peer, peer_tick, weather(second), kSecond);
        if (second >= 300)
            Pass(joiner, joiner_tick, weather(second), kSecond);
    }
    EXPECT_EQ(Records(peer), Records(host));
    EXPECT_EQ(Records(joiner), Records(host));
    EXPECT_GT(host.Find(1)->bed.transitions, 2u) << "The use must change the fire";
}

TEST(HearthsTest, ReplicationCarriesTheFire) {
    Hearths host, guest;
    ASSERT_NO_FATAL_FAILURE(Reach(host, FuelBedState::Burning));
    const auto registry = [](Hearths& hearths) {
        ComponentRegistry result;
        EXPECT_EQ(result.Add(hearths.Module().components), ComponentResult::Ok);
        return result;
    };
    const auto host_registry = registry(host);
    const auto guest_registry = registry(guest);
    N::ReplicationServer server;
    auto [server_end, client_end] = N::MakeLoopbackPair();
    server.AddClient(1, server_end.get());
    N::ReplicationClient client(1, client_end.get());
    client.components().SetRegistry(guest_registry);
    entt::registry entities;
    std::string error;
    std::uint64_t tick = 5;
    for (int step = 0; step < 3; ++step) {
        Pass(host, tick, kDry, 40);
        ASSERT_EQ(server.BroadcastComponents(tick, host_registry, entities, error), 1u) << error;
        client.PumpInbound();
        ASSERT_TRUE(client.components().error().empty()) << client.components().error();
        guest_registry.Restore(entities, client.components().blocks(), ComponentScope::Required);
        EXPECT_EQ(Records(guest), Records(host));
    }
}

class HearthSessionTest : public ::testing::Test {
protected:
    void SetUp() override {
        m_jobs.startup(1);
    }
    std::unique_ptr<GameSession> Session(Hearths* hearths,
                                         bool persistent = true,
                                         std::uint16_t rain = 0,
                                         Luminumbra::Systems::WeatherCategory category =
                                             Luminumbra::Systems::WeatherCategory::Rain) {
        auto session = std::make_unique<GameSession>(
            Luminumbra::world::OwnerContinuationOptions{.owner_continuation = !persistent});
        session->SetRootPath(m_root.root_string());
        session->SetJobSystem(&m_jobs);
        session->SetActiveRegionsEnabled(true);
        session->SetAetherStateEnabled(!persistent);
        session->SetWeatherRainEnabled(false);
        if (std::string error; hearths && !hearths->Register(*session, error))
            throw std::runtime_error(error);
        if (rain != 0) {
            Luminumbra::Systems::WeatherSchedule schedule;
            schedule.phases = {{.category = category, .precipitation = rain}};
            if (!session->SetWeatherSchedule(schedule))
                throw std::runtime_error("The weather was refused");
        }
        if (!(persistent ? session->CreateWorld("Hearths", "4242", "default")
                         : session->CreateTransientWorld("Hearths", "4242", "default")))
            throw std::runtime_error(session->GetWorldOpenError());
        return session;
    }
    static void Command(GameSession& session, std::string_view line) {
        using namespace Luminumbra::Commands;
        const auto result = session.SubmitCommand(
            line, {EntryPoint::Shortcut, Authority::Authoritative, Permission::Modify});
        ASSERT_EQ(result.status, Status::Queued) << line << ": " << result.message;
    }
    static void Tick(GameSession& session, int ticks = 1) {
        for (int i = 0; i < ticks; ++i) {
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            ASSERT_FALSE(session.GetRegionSchedulerFault());
        }
    }
    static std::string Hash(GameSession& session) {
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        return result.capture ? result.capture->composite : std::string{};
    }

    Luminumbra::TestSupport::HeadlessRoot m_root;
    Luminumbra::JobSystem m_jobs;
};

TEST_F(HearthSessionTest, TwoPlayersCannotTakeTheLastLog) {
    Hearths hearths;
    auto session = Session(&hearths);
    Command(*session, "hearth.place 1.5 2 -3 1 1");
    Command(*session, "hearth.add 1");
    Command(*session, "hearth.add 1");
    Command(*session, "hearth.add 2");
    Command(*session, "hearth.add 1.5");
    Tick(*session);
    using Luminumbra::Commands::Status;
    const auto results = session->TakeCommandResults();
    ASSERT_EQ(results.size(), 5u);
    EXPECT_EQ(results[0].result.message, "Hearth 1: cold, 1 logs beside it");
    EXPECT_EQ(results[1].result.status, Status::Ok);
    EXPECT_EQ(results[2].result.status, Status::Failed);
    EXPECT_EQ(results[2].result.message, "There is no wood left");
    EXPECT_EQ(results[3].result.message, "There is no such hearth");
    EXPECT_EQ(results[4].result.status, Status::InvalidInput);
    EXPECT_EQ(StateOf(hearths), FuelBedState::Laid);
}

TEST_F(HearthSessionTest, AFireBurnsInTheSessionAndIsHashed) {
    Hearths hearths;
    auto session = Session(&hearths);
    for (const auto* line : {"hearth.place 0 0 0 1", "hearth.add 1", "hearth.light 1"})
        Command(*session, line);
    Tick(*session);
    ASSERT_EQ(StateOf(hearths), FuelBedState::Burning);
    const auto fuel = Fuel(*hearths.Find(1));
    const auto hash = Hash(*session);
    ASSERT_FALSE(hash.empty());
    Tick(*session, 10);
    EXPECT_LE(Fuel(*hearths.Find(1)) + 10 * Hearths::Rules().Tuning().burn_per_tick, fuel);
    EXPECT_NE(Hash(*session), hash);
    const auto burning = Hash(*session);
    ASSERT_TRUE(hearths.PutOut(1).ok());
    EXPECT_NE(Hash(*session), burning) << "The fire itself is authority, not only the clock";
}

TEST_F(HearthSessionTest, RainReachesOnlyAnOpenHearth) {
    Hearths hearths;
    auto session = Session(&hearths, true, 65535);
    for (const auto* line : {"hearth.place 0 0 0 1", "hearth.place 0 0 0 0"})
        Command(*session, line);
    for (const auto* line : {"hearth.add 1", "hearth.add 2", "hearth.light 1", "hearth.light 2"})
        Command(*session, line);
    Tick(*session, 30);
    EXPECT_EQ(hearths.Find(1)->weather.rain_milli, 1000u);
    EXPECT_GT(hearths.Find(1)->bed.slots[0].log.moisture, 0u);
    EXPECT_EQ(hearths.Find(2)->bed.slots[0].log.moisture, 0u);
}

TEST_F(HearthSessionTest, ScheduledRainPutsAFireOutInTheWindowAndSnowDoesNot) {
    using Luminumbra::Systems::WeatherCategory;
    for (const auto category : {WeatherCategory::Rain, WeatherCategory::Snow}) {
        Hearths hearths;
        auto session = Session(&hearths, false, 39321, category); // 0.6
        for (const auto* line : {"hearth.place 0 0 0 1", "hearth.add 1", "hearth.light 1"})
            Command(*session, line);
        Tick(*session, 60 * 30);
        EXPECT_EQ(StateOf(hearths), FuelBedState::Burning);
        Tick(*session, 30 * 30);
        const bool snow = category == WeatherCategory::Snow;
        EXPECT_EQ(StateOf(hearths), snow ? FuelBedState::Burning : FuelBedState::Wet);
        EXPECT_EQ(hearths.Find(1)->weather.rain_milli, snow ? 0u : 600u);
    }
}

TEST_F(HearthSessionTest, SavesHoldEveryStateAndNewWorldsHaveNoFire) {
    for (const auto state : kStates) {
        SCOPED_TRACE(static_cast<int>(state));
        Hearths hearths;
        auto session = Session(&hearths);
        ASSERT_NO_FATAL_FAILURE(Reach(hearths, state));
        const auto records = Records(hearths);
        const auto hash = Hash(*session);
        const auto save = m_root.path() / ("state" + std::to_string(static_cast<int>(state)));
        ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
        ASSERT_TRUE(hearths.Remove(1).ok());
        ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
        EXPECT_EQ(Records(hearths), records);
        EXPECT_EQ(Hash(*session), hash);
        if (state != FuelBedState::Burning)
            continue;
        // A build without hearths must not open the world and lose the fire.
        EXPECT_FALSE(Session(nullptr)->LoadWorldStateFrom(save));
        ASSERT_TRUE(session->CreateWorld("Second", "4243", "default"));
        EXPECT_TRUE(hearths.All().empty());
    }
}

TEST_F(HearthSessionTest, AWorldWithoutAHearthKeepsItsHash) {
    Hearths hearths;
    auto plain = Session(nullptr);
    const auto hash = Hash(*plain);
    ASSERT_FALSE(hash.empty());
    EXPECT_EQ(Hash(*Session(&hearths)), hash);
}

TEST_F(HearthSessionTest, ACheckpointContinuesTheFire) {
    Hearths hearths, received;
    auto host = Session(&hearths, false);
    for (const auto* line : {"hearth.place 0 0 0 1", "hearth.add 1", "hearth.light 1"})
        Command(*host, line);
    Tick(*host, 3);
    RuntimeCheckpointReport report;
    std::string bytes;
    const auto frozen = RuntimeCheckpoint::Capture(*host, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    const auto world =
        RuntimeCheckpoint::Restore(bytes, Session(&received, false), m_root.path(), report);
    ASSERT_TRUE(world) << report.error;
    EXPECT_EQ(Records(received), Records(hearths));
    for (int i = 0; i < 30; ++i) {
        if (i == 10) {
            Command(*host, "hearth.put_out 1");
            Command(world->session(), "hearth.put_out 1");
        }
        Tick(*host);
        Tick(world->session());
        ASSERT_EQ(Records(received), Records(hearths)) << i;
    }
    EXPECT_EQ(StateOf(received), FuelBedState::Embers);
    EXPECT_EQ(Hash(world->session()), Hash(*host));
}

} // namespace
