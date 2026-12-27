#include "../support/OptionalValue.h"
#include "../support/SessionJoinLink.h"

#include "luminumbra_common/net/SessionJoin.h"
#include "luminumbra_common/net/SessionLink.h"
#include "luminumbra_common/net/SessionProof.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::Net;
using Luminumbra::TestSupport::LinkEnd;
using Luminumbra::TestSupport::LinkFaults;
using Luminumbra::TestSupport::LinkState;

constexpr std::uint64_t kFingerprint = 0xF00D;
constexpr std::uint64_t kRockKit = 0x20CC;

// A small deterministic world. Its hash covers every value, so a missed or repeated record
// shows up at once.
struct ToyWorld {
    struct Avatar {
        std::uint32_t epoch = 0;
        bool suspended = false;
        std::uint64_t place = 0;
    };
    std::uint64_t tick = 0;
    std::uint64_t mixed = 1;
    std::map<std::uint64_t, Avatar> avatars;
    std::size_t padding = 0;

    std::string Save() const {
        std::string text = std::to_string(tick) + " " + std::to_string(mixed) + " " +
                           std::to_string(avatars.size());
        for (const auto& [player, avatar] : avatars)
            text += " " + std::to_string(player) + " " + std::to_string(avatar.epoch) + " " +
                    std::to_string(avatar.suspended) + " " + std::to_string(avatar.place);
        return text + " " + std::string(padding, '.');
    }
    void Load(const std::string& text) {
        std::size_t at = 0;
        const auto next = [&] {
            std::size_t used = 0;
            const auto value = std::stoull(text.substr(at, 32), &used);
            at += used;
            return value;
        };
        tick = next();
        mixed = next();
        avatars.clear();
        for (auto count = next(); count > 0; --count) {
            const auto player = next();
            auto& avatar = avatars[player];
            avatar.epoch = static_cast<std::uint32_t>(next());
            avatar.suspended = next() != 0;
            avatar.place = next();
        }
    }
    std::uint64_t Hash() const {
        std::uint64_t hash = mixed ^ tick * 0x9E3779B97F4A7C15ull;
        for (const auto& [player, avatar] : avatars)
            hash = luminumbra::core::DeterministicRng::mix(
                hash ^ player ^ avatar.epoch * 31 ^ avatar.suspended * 77 ^ avatar.place * 131);
        return hash;
    }
    // False when an event does not fit the world, such as a second avatar.
    bool Apply(const SessionTickRecord& record) {
        if (record.tick != tick + 1)
            return false;
        for (const auto& event : record.events) {
            const auto found = avatars.find(event.player);
            const bool known = found != avatars.end();
            if (known == (event.kind == SessionEventKind::Activate))
                return false;
            switch (event.kind) {
                case SessionEventKind::Activate:
                    avatars[event.player] = {event.epoch, false, event.spawn.at(0)};
                    break;
                case SessionEventKind::Suspend:
                    if (found->second.suspended)
                        return false;
                    found->second.suspended = true;
                    break;
                case SessionEventKind::Resume:
                    if (!found->second.suspended)
                        return false;
                    found->second.suspended = false;
                    found->second.epoch = event.epoch;
                    break;
                case SessionEventKind::Depart:
                    avatars.erase(found);
                    break;
            }
        }
        for (const auto& input : record.inputs) {
            const auto found = avatars.find(input.player);
            if (found == avatars.end() || found->second.suspended)
                return false;
            for (const auto byte : input.bytes)
                found->second.place = found->second.place * 3 + byte;
        }
        mixed = luminumbra::core::DeterministicRng::mix(mixed + tick);
        ++tick;
        return true;
    }
};

struct Client {
    ToyWorld world;
    std::shared_ptr<LinkState> link;
    // A test can speak for the player through it.
    std::shared_ptr<SessionLink> sealed;
    std::unique_ptr<SessionJoinClient> join;
    int restores = 0;
    int restore_delay = 0;
    bool corrupt = false;
    std::uint8_t input = 0;
    // The process hangs with an open connection.
    bool frozen = false;

    SessionJoinClientHooks Hooks() {
        return {.restore =
                    [this](std::uint64_t tick, const std::string& bytes) {
                        if (restore_delay > 0) {
                            --restore_delay;
                            return JoinWork::Pending;
                        }
                        ++restores;
                        world.Load(bytes);
                        return world.tick == tick ? JoinWork::Ready : JoinWork::Failed;
                    },
                .apply =
                    [this](const SessionTickRecord& record,
                           bool verify,
                           std::optional<std::uint64_t>& hash) {
                        if (!world.Apply(record))
                            return false;
                        if (corrupt)
                            ++world.mixed;
                        if (verify)
                            hash = world.Hash();
                        return true;
                    }};
    }
    std::uint64_t player() const {
        return join->player();
    }
};

class SessionJoinTest : public testing::Test {
protected:
    SessionJoinHostConfig config;
    ToyWorld world;
    std::unique_ptr<SessionJoinHost> host;
    std::vector<std::unique_ptr<Client>> clients;
    int checkpoints = 0;
    int checkpoint_delay = 0;
    bool checkpoint_fails = false;
    bool spawn_ready = true;
    std::uint64_t verify_every = 3;
    std::uint64_t player_rock_kit = kRockKit;
    // The world that the next players prepared, when it is not the one of the host.
    std::optional<SessionWorldInfo> player_world;
    // The secret of the installation that the next players come from.
    std::optional<SessionCredential> player_identity;
    // The character that the next players ask to begin as.
    std::string player_character;
    std::vector<luminumbra::mods::PackageIdentity> player_packages;
    // Where the next players connect from.
    std::string player_address;
    std::optional<std::pair<int, JoinCheckpoint>> encoding;
    // Every event the host published, to look for duplicates.
    std::vector<SessionEvent> events;
    std::map<std::uint64_t, std::uint64_t> hashes;

    void SetUp() override {
        config.fingerprint = kFingerprint;
        config.rock_kit = kRockKit;
        config.limits.players = 4;
        config.limits.piece_bytes = 1000;
        // Several windows per checkpoint, so tests can stop in the middle of a transfer.
        config.limits.piece_window = 8;
        config.limits.stall_ticks = 120;
        config.limits.join_ticks = 1500;
        world.padding = 40000;
        world.avatars[1] = {};
    }

    void Start() {
        host = std::make_unique<SessionJoinHost>(
            config,
            SessionJoinHostHooks{
                .checkpoint =
                    [this](JoinCheckpoint& out) {
                        if (checkpoint_fails)
                            return JoinWork::Failed;
                        if (!encoding) {
                            ++checkpoints;
                            encoding = {
                                checkpoint_delay,
                                {world.tick, std::make_shared<const std::string>(world.Save())}};
                        }
                        if (encoding->first-- > 0)
                            return JoinWork::Pending;
                        out = std::move(encoding->second);
                        encoding.reset();
                        return JoinWork::Ready;
                    },
                .spawn =
                    [this](std::uint64_t player, std::vector<std::uint8_t>& spawn) {
                        spawn = {static_cast<std::uint8_t>(player)};
                        return spawn_ready;
                    }});
    }

    // The player returns with the world it had when the connection broke.
    Client& Return(const Client& old,
                   std::optional<SessionResume> resume,
                   LinkFaults faults = {},
                   std::uint64_t fingerprint = kFingerprint) {
        auto& client = Join(faults, fingerprint, resume);
        client.world = old.world;
        return client;
    }
    Client& Return(const Client& old, LinkFaults faults = {}) {
        return Return(old, old.join->resume(), faults);
    }
    static SessionResume ResumeOf(const Client& client) {
        const auto resume = client.join->resume();
        if (resume)
            return *resume;
        ADD_FAILURE() << "The player has nothing to return with";
        return {};
    }
    static void Break(Client& client) {
        client.link->open[1] = false;
    }
    Client& Join(LinkFaults faults = {},
                 std::uint64_t fingerprint = kFingerprint,
                 std::optional<SessionResume> resume = std::nullopt) {
        auto& client = *clients.emplace_back(std::make_unique<Client>());
        client.link = std::make_shared<LinkState>();
        client.link->faults = faults;
        client.link->address = player_address;
        SessionJoinClientConfig settings;
        settings.fingerprint = fingerprint;
        settings.rock_kit = player_rock_kit;
        settings.packages = player_packages;
        settings.resume = resume;
        settings.identity = player_identity;
        settings.character = player_character;
        settings.world = player_world.value_or(config.world);
        client.sealed = std::make_shared<SessionLink>(std::make_shared<LinkEnd>(client.link, 1),
                                                      SessionProofSide::Player);
        client.join = std::make_unique<SessionJoinClient>(client.sealed, settings, client.Hooks());
        EXPECT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(client.link, 0)));
        return client;
    }
    // Encrypts the links. The requests of these players are then on their way.
    void Meet(std::initializer_list<Client*> players) {
        for (auto* player : players)
            player->join->Poll();
        host->Poll();
        for (auto* player : players) {
            player->join->Poll();
            EXPECT_TRUE(player->sealed->sealed());
        }
    }
    // A connection that a test speaks through by hand.
    std::shared_ptr<SessionLink> Dial(const std::shared_ptr<LinkState>& state) {
        auto peer = std::make_shared<SessionLink>(std::make_shared<LinkEnd>(state, 1),
                                                  SessionProofSide::Player);
        EXPECT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(state, 0)));
        peer->Greet();
        host->Poll();
        SessionFrame none;
        EXPECT_FALSE(peer->TryReceiveFrame(none));
        EXPECT_TRUE(peer->sealed());
        return peer;
    }

    void Step() {
        const auto before = world.tick;
        host->Poll();
        const std::vector<SessionInput> local{{1, {static_cast<std::uint8_t>(before)}}};
        const auto& record = host->BeginTick(local);
        events.insert(events.end(), record.events.begin(), record.events.end());
        ASSERT_TRUE(world.Apply(record));
        host->EndTick(world.tick % verify_every == 0 ? std::optional(world.Hash()) : std::nullopt);
        hashes[world.tick] = world.Hash();
        for (auto& client : clients) {
            client->link->Advance();
            if (client->frozen)
                continue;
            client->join->Poll();
            if (client->input)
                (void)client->join->SendInput(std::vector<std::uint8_t>{client->input});
        }
    }
    void Steps(int count) {
        for (int i = 0; i < count; ++i)
            ASSERT_NO_FATAL_FAILURE(Step());
    }
    template<typename Done>
    void Until(const Done& done, int limit = 3000) {
        for (int i = 0; i < limit && !done(); ++i)
            ASSERT_NO_FATAL_FAILURE(Step());
        ASSERT_TRUE(done());
    }
    static bool Active(const Client& client) {
        return client.join->phase() == SessionJoinPhase::Active;
    }
    static bool Failed(const Client& client) {
        return client.join->phase() == SessionJoinPhase::Failed;
    }
    // The client is close behind and its world is the one the host had at that tick.
    void ExpectSame(const Client& client) const {
        EXPECT_LE(world.tick - client.world.tick, 60u);
        ASSERT_TRUE(hashes.contains(client.world.tick));
        EXPECT_EQ(client.world.Hash(), hashes.at(client.world.tick));
    }
    int Count(SessionEventKind kind, std::uint64_t player) const {
        return static_cast<int>(std::ranges::count_if(events, [&](const auto& event) {
            return event.kind == kind && event.player == player;
        }));
    }
    void ExpectNoTrace() {
        EXPECT_EQ(world.avatars.size(), 1u);
        EXPECT_TRUE(events.empty());
        const auto status = host->status();
        EXPECT_EQ(status.joining, 0u);
        EXPECT_EQ(status.in_world, 0u);
        EXPECT_EQ(status.checkpoints, 0u);
    }
    // One avatar, created once, whose events alternate as they must.
    void ExpectOneAvatar(std::uint64_t player, int returns) const {
        EXPECT_EQ(Count(SessionEventKind::Activate, player), 1);
        EXPECT_EQ(Count(SessionEventKind::Suspend, player), returns);
        EXPECT_EQ(Count(SessionEventKind::Resume, player), returns);
        EXPECT_EQ(Count(SessionEventKind::Depart, player), 0);
        EXPECT_EQ(world.avatars.at(player).epoch, static_cast<std::uint32_t>(returns + 1));
    }
};

TEST_F(SessionJoinTest, JoinsAContinuingWorldOnce) {
    checkpoint_delay = 7;
    Start();
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    auto& client = Join({.latency = 3});
    client.restore_delay = 10;
    client.input = 5;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    EXPECT_EQ(client.player(), 2u);
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    EXPECT_EQ(Count(SessionEventKind::Activate, 2), 1);
    EXPECT_EQ(world.avatars.at(2).epoch, 1u);
    EXPECT_GT(world.avatars.at(2).place, 100u);
    EXPECT_EQ(client.restores, 1);
    EXPECT_EQ(checkpoints, 1);
    EXPECT_EQ(host->status().checkpoints, 0u);
    ExpectSame(client);

    client.join->Leave();
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_EQ(Count(SessionEventKind::Depart, 2), 1);
    EXPECT_EQ(world.avatars.size(), 1u);
    EXPECT_EQ(host->status().in_world, 0u);
    // Identities are not used again.
    auto& second = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(second); }));
    EXPECT_EQ(second.player(), 3u);
}

// The host knows which character each new player asked for, as sent and by player, so that
// it can decide which one the player gets. A player that did not ask has none; text that is
// not an id is never sent.
TEST_F(SessionJoinTest, TheHostLearnsWhichCharacterANewPlayerAskedFor) {
    Start();
    player_character = "dipsnout";
    auto& asked = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(asked); }));
    player_character.clear();
    auto& silent = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(silent); }));
    player_character = "Not An Id";
    auto& unclean = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(unclean); }));
    EXPECT_EQ(host->RequestedCharacter(asked.player()), "dipsnout");
    EXPECT_EQ(host->RequestedCharacter(silent.player()), "");
    EXPECT_EQ(host->RequestedCharacter(unclean.player()), "");
    EXPECT_EQ(host->RequestedCharacter(999), "");
}

TEST_F(SessionJoinTest, LossAndReorderingOnlyDelayAJoin) {
    config.limits.resend_ticks = 6;
    for (std::uint64_t seed = 1; seed <= 12; ++seed) {
        SCOPED_TRACE(seed);
        clients.clear();
        events.clear();
        encoding.reset();
        world.avatars = {{1, {}}};
        config.completed_tick = world.tick;
        Start();
        auto& client = Join({.latency = 2, .jitter = 5, .drop_one_in = 5, .seed = seed});
        client.input = 3;
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
        ASSERT_NO_FATAL_FAILURE(Steps(100));
        EXPECT_TRUE(Active(client)) << DescribeSessionJoinRefusal(client.join->refusal());
        EXPECT_EQ(Count(SessionEventKind::Activate, 2), 1);
        EXPECT_EQ(world.avatars.size(), 2u);
        ExpectSame(client);
    }
}

TEST_F(SessionJoinTest, SimultaneousJoinsShareACheckpointAndObeyCapacity) {
    config.limits.players = 3;
    checkpoint_delay = 5;
    Start();
    auto& first = Join();
    auto& second = Join();
    auto& third = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(first) && Active(second); }));
    EXPECT_TRUE(Failed(third));
    EXPECT_EQ(third.join->refusal(), SessionJoinRefusal::Full);
    EXPECT_EQ(third.player(), 0u);
    EXPECT_EQ(checkpoints, 1);
    EXPECT_NE(first.player(), second.player());
    EXPECT_EQ(world.avatars.size(), 3u);
    ASSERT_NO_FATAL_FAILURE(Steps(30));
    ExpectSame(first);
    ExpectSame(second);
    EXPECT_FALSE(host->status().accepting_new);

    first.join->Leave();
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    EXPECT_TRUE(host->status().accepting_new);
    auto& later = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(later); }));
}

TEST_F(SessionJoinTest, LimitsConcurrentTransfersAndOpenConnections) {
    config.limits.joining = 1;
    config.limits.connections = 2;
    Start();
    auto& first = Join();
    auto& second = Join();
    auto extra = std::make_shared<LinkState>();
    EXPECT_FALSE(host->AddConnection(std::make_shared<LinkEnd>(extra, 0)));
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(first); }));
    EXPECT_EQ(second.join->refusal(), SessionJoinRefusal::Busy);

    // A connection that says nothing is closed.
    EXPECT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(extra, 0)));
    ASSERT_NO_FATAL_FAILURE(Steps(160));
    EXPECT_FALSE(extra->open[0]);
    EXPECT_EQ(host->status().connections, 0u);
}

TEST_F(SessionJoinTest, OneAddressCannotHoldEveryConnection) {
    config.limits.connections = 3;
    config.limits.connections_per_address = 2;
    Start();
    std::vector<std::shared_ptr<LinkState>> silent;
    const auto dial = [&](const char* address) {
        silent.push_back(std::make_shared<LinkState>());
        silent.back()->address = address;
        return host->AddConnection(std::make_shared<LinkEnd>(silent.back(), 0));
    };
    EXPECT_TRUE(dial("10.0.0.1"));
    EXPECT_TRUE(dial("10.0.0.1"));
    EXPECT_FALSE(dial("10.0.0.1"));
    EXPECT_TRUE(dial("10.0.0.2"));
    EXPECT_FALSE(dial("10.0.0.3")) << "the others have only just come";

    // They had their time, so a newer connection takes the place of the oldest.
    ASSERT_NO_FATAL_FAILURE(Steps(30));
    EXPECT_TRUE(dial("10.0.0.1"));
    EXPECT_FALSE(silent[0]->open[0]);
    EXPECT_TRUE(silent[1]->open[0]);
    player_address = "10.0.0.3";
    auto& client = Join();
    EXPECT_FALSE(silent[1]->open[0]);
    EXPECT_TRUE(silent[3]->open[0]);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
}

TEST_F(SessionJoinTest, AConnectionThatDoesNotEncryptIsClosedSoon) {
    config.limits.unsealed_ticks = 20;
    Start();
    auto silent = std::make_shared<LinkState>();
    auto slow = std::make_shared<LinkState>();
    EXPECT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(silent, 0)));
    const auto peer = Dial(slow);
    ASSERT_NO_FATAL_FAILURE(Steps(18));
    EXPECT_TRUE(silent->open[0]);
    ASSERT_NO_FATAL_FAILURE(Steps(4));
    EXPECT_FALSE(silent->open[0]);
    EXPECT_TRUE(slow->open[0]);
    EXPECT_EQ(host->status().last_refusal, SessionJoinRefusal::Timeout);
}

TEST_F(SessionJoinTest, OneAddressCannotHoldEveryPlace) {
    config.limits.players_per_address = 2;
    Start();
    player_address = "10.0.0.1";
    auto& first = Join();
    auto& second = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(first) && Active(second); }));
    auto& third = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(third); }));
    EXPECT_EQ(third.join->refusal(), SessionJoinRefusal::Full);
    // It keeps nobody else out, and its own players still return.
    player_address = "10.0.0.2";
    auto& other = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(other); }));
    Break(first);
    player_address = "10.0.0.1";
    auto& again = Return(first);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(again); }));
    EXPECT_EQ(again.player(), first.player());

    second.join->Leave();
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& late = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(late); }));
}

TEST_F(SessionJoinTest, JoinersOfOneAddressDoNotKeepOthersWaiting) {
    config.limits.players = 6;
    config.limits.joining = 2;
    spawn_ready = false;
    Start();
    player_address = "10.0.0.1";
    auto& first = Join();
    auto& second = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return host->status().joining == 2; }));
    player_address = "10.0.0.2";
    auto& other = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(second); }));
    EXPECT_EQ(second.join->refusal(), SessionJoinRefusal::Busy);
    EXPECT_EQ(host->status().joining, 2u);
    // Now each address has one, so nobody has to give way.
    player_address = "10.0.0.3";
    auto& late = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(late); }));
    EXPECT_EQ(late.join->refusal(), SessionJoinRefusal::Busy);
    spawn_ready = true;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(first) && Active(other); }));
}

TEST_F(SessionJoinTest, OneCredentialUsedTwiceAtOnceGivesOneAvatar) {
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    const auto resume = ResumeOf(client);
    Break(client);
    auto& one = Return(client, resume);
    auto& two = Return(client, resume);
    Meet({&one, &two});
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(one) || Active(two); }));
    ASSERT_NO_FATAL_FAILURE(Steps(60));
    EXPECT_NE(Active(one), Active(two));
    EXPECT_NE(Failed(one), Failed(two));
    EXPECT_EQ(host->status().in_world, 1u);
    EXPECT_EQ(Count(SessionEventKind::Activate, client.player()), 1);
    EXPECT_EQ(Count(SessionEventKind::Resume, client.player()), 1);
    // The one that got in has a newer credential, and that ended this one.
    auto& late = Return(client, resume);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(late); }));
    EXPECT_EQ(late.join->refusal(), SessionJoinRefusal::Credential);
    EXPECT_NE(Active(one), Active(two));
}

TEST_F(SessionJoinTest, AnotherRockKitIsNamedAsTheCause) {
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    // Another kit also changes the fingerprint. The answer still names the kit.
    std::vector<Client*> refused;
    for (const std::uint64_t kit : {kRockKit + 1, std::uint64_t{0}}) {
        player_rock_kit = kit;
        refused.push_back(&Join({}, kFingerprint + 1));
        refused.push_back(&Return(client, client.join->resume(), {}, kFingerprint + 1));
    }
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    for (const auto* attempt : refused)
        EXPECT_EQ(attempt->join->refusal(), SessionJoinRefusal::RockKit);
    EXPECT_TRUE(Active(client));
}

TEST_F(SessionJoinTest, AnotherPackageIsNamedAsTheCause) {
    config.packages = {{"test.fire", 1}, {"test.water", 2}};
    player_packages = config.packages;
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    using Packages = std::vector<luminumbra::mods::PackageIdentity>;
    const std::pair<Packages, std::string> cases[] = {
        {{{"test.fire", 1}, {"test.water", 3}},
         "Package 'test.water' is different on the two sides."},
        {{{"test.fire", 1}}, "The other side has package 'test.water', this side does not."},
        {{{"test.fire", 1}, {"test.water", 2}, {"test.wind", 4}},
         "This side has package 'test.wind', the other side does not."},
        {{{"test.water", 2}, {"test.fire", 1}},
         "Package 'test.water' loads in another order on the other side."},
    };
    for (const auto& [packages, detail] : cases) {
        player_packages = packages;
        // Other packages can change the fingerprint too. The answer still names the package.
        const Client* const refused[] = {
            &Join(),
            &Join({}, kFingerprint + 1),
            &Return(client, client.join->resume(), {}, kFingerprint + 1),
        };
        // The host lets only a few connections wait, so each case ends before the next.
        ASSERT_NO_FATAL_FAILURE(Steps(10));
        for (const auto* attempt : refused) {
            EXPECT_EQ(attempt->join->refusal(), SessionJoinRefusal::Package);
            EXPECT_EQ(attempt->join->refusal_detail(), detail);
        }
    }
    EXPECT_TRUE(Active(client));
}

TEST_F(SessionJoinTest, IncompatiblePeersAreRefusedBeforeACheckpoint) {
    Start();
    auto& other = Join({}, kFingerprint + 1);
    auto state = std::make_shared<LinkState>();
    LinkEnd peer(state, 1);
    ASSERT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(state, 0)));
    ASSERT_TRUE(peer.SendFrame(EncodeSessionHello({.version = kSessionJoinVersion - 1})));
    auto garbage = std::make_shared<LinkState>();
    LinkEnd noise(garbage, 1);
    ASSERT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(garbage, 0)));
    ASSERT_TRUE(noise.SendFrame({0x20, 1, 2, 3}));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_EQ(other.join->refusal(), SessionJoinRefusal::Incompatible);
    std::vector<std::uint8_t> frame;
    SessionJoinRefusal refusal{};
    ASSERT_TRUE(peer.TryReceiveFrame(frame));
    ASSERT_TRUE(DecodeSessionJoinRefuse(frame, refusal));
    EXPECT_EQ(refusal, SessionJoinRefusal::Version);
    ASSERT_TRUE(noise.TryReceiveFrame(frame));
    ASSERT_TRUE(DecodeSessionJoinRefuse(frame, refusal));
    EXPECT_EQ(refusal, SessionJoinRefusal::Protocol);
    EXPECT_EQ(checkpoints, 0);
    ExpectNoTrace();
}

TEST_F(SessionJoinTest, AskingForTheWorldTakesNoPlace) {
    config.world = {.seed = 77, .preset = "islands"};
    Start();
    auto state = std::make_shared<LinkState>();
    LinkEnd peer(state, 1);
    ASSERT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(state, 0)));
    ASSERT_TRUE(peer.SendFrame(EncodeSessionAsk()));
    ASSERT_TRUE(peer.SendFrame(EncodeSessionAsk()));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    std::vector<std::uint8_t> frame;
    ASSERT_TRUE(peer.TryReceiveFrame(frame));
    SessionWorldInfo answer;
    ASSERT_TRUE(DecodeSessionWorld(frame, answer));
    EXPECT_EQ(answer.version, kSessionJoinVersion);
    EXPECT_EQ(answer.seed, 77u);
    EXPECT_EQ(answer.preset, "islands");
    EXPECT_FALSE(peer.TryReceiveFrame(frame)) << "one answer per connection";
    EXPECT_EQ(host->status().connections, 0u);
    EXPECT_EQ(host->status().last_refusal, SessionJoinRefusal::None);
    ASSERT_NO_FATAL_FAILURE(Steps(static_cast<int>(config.limits.close_ticks) + 1));
    EXPECT_FALSE(peer.IsPeerConnected());
    EXPECT_EQ(checkpoints, 0);
    ExpectNoTrace();
}

// The join ends at every stage in turn. The world must look as if it never began.
TEST_F(SessionJoinTest, InterruptedJoinsLeaveNothingBehind) {
    checkpoint_delay = 4;
    Start();
    spawn_ready = false;
    using Phase = SessionJoinPhase;
    for (const auto stage : {Phase::Requesting, Phase::Transferring, Phase::CatchingUp}) {
        for (const int how : {0, 1, 2}) {
            SCOPED_TRACE(testing::Message() << static_cast<int>(stage) << " " << how);
            auto& client = Join({.latency = 1});
            ASSERT_NO_FATAL_FAILURE(Step());
            ASSERT_NO_FATAL_FAILURE(Until([&] { return client.join->phase() == stage; }));
            if (how == 0)
                client.join->Leave();
            else if (how == 1)
                client.link->open[1] = false;
            else
                client.link->silent = true;
            ASSERT_NO_FATAL_FAILURE(Steps(how == 2 ? 200 : 10));
            ExpectNoTrace();
            clients.clear();
        }
    }
    spawn_ready = true;
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    ExpectSame(client);
}

TEST_F(SessionJoinTest, APlayerThatGaveUpWaitingFindsItsPlaceFree) {
    config.limits.players = 2;
    checkpoint_delay = 20;
    Start();
    auto& impatient = Join();
    Steps(3);
    ASSERT_EQ(impatient.join->phase(), SessionJoinPhase::Requesting);
    ASSERT_FALSE(host->status().accepting_new);

    // The host sees the closed link and the new request in the same Poll.
    Break(impatient);
    auto& again = Join();
    Meet({&again});
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(again); }));
    EXPECT_EQ(world.avatars.size(), 2u);
    ExpectSame(again);
}

TEST_F(SessionJoinTest, AConnectionThatClosedBeforeTheHostLookedTakesNoPlace) {
    config.limits.players = 2;
    Start();
    // A starting host reads nothing yet. The player gives up and dials again, twice.
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto& gone = Join();
        Meet({&gone});
        Break(gone);
    }
    auto& again = Join();
    again.join->Poll();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(again) || Failed(again); }));
    EXPECT_TRUE(Active(again)) << DescribeSessionJoinRefusal(again.join->refusal());
    EXPECT_EQ(world.avatars.size(), 2u);
    ExpectSame(again);
}

TEST_F(SessionJoinTest, OnlyTheOwnerGetsAHeldPlace) {
    config.limits.players = 2;
    checkpoint_delay = 20;
    Start();
    // While the first player is connected its place is taken, even before it has a world.
    auto& owner = Join();
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    ASSERT_EQ(owner.join->phase(), SessionJoinPhase::Requesting);
    auto& newcomer = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(newcomer); }));
    EXPECT_EQ(newcomer.join->refusal(), SessionJoinRefusal::Full);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(owner); }));

    // The host sees the lost link, a new player and a false claim in the same Poll.
    auto forged = ResumeOf(owner);
    forged.credential[0] ^= 1;
    forged.entered = false;
    auto& other = Join();
    auto& thief = Return(owner, forged);
    Meet({&other, &thief});
    Break(owner);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(other) && Failed(thief); }));
    EXPECT_EQ(other.join->refusal(), SessionJoinRefusal::Full);
    EXPECT_EQ(thief.join->refusal(), SessionJoinRefusal::Credential);
    // All that a false claim leaves is an ordinary join, and the session is full.
    auto& retry = Return(thief);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(retry); }));
    EXPECT_EQ(retry.join->refusal(), SessionJoinRefusal::Full);
    EXPECT_EQ(Count(SessionEventKind::Depart, 2), 0);
    EXPECT_EQ(world.avatars.size(), 2u);

    auto& back = Return(owner);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    EXPECT_EQ(back.player(), owner.player());
    ExpectOneAvatar(2, 1);
}

TEST_F(SessionJoinTest, AJoinLostBeforeItsAvatarStartsAgain) {
    config.limits.players = 2;
    Start();
    using Phase = SessionJoinPhase;
    for (const auto stage : {Phase::Transferring, Phase::CatchingUp}) {
        SCOPED_TRACE(static_cast<int>(stage));
        spawn_ready = false;
        auto& client = Join({.latency = 1});
        ASSERT_NO_FATAL_FAILURE(Until([&] { return client.join->phase() == stage; }));
        const auto lost = client.player();
        ASSERT_NE(lost, 0u);
        Break(client);
        ASSERT_NO_FATAL_FAILURE(Steps(5));
        ExpectNoTrace();

        // The host kept nothing, so the old credential is worth nothing.
        auto& back = Return(client);
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(back); }));
        EXPECT_EQ(back.join->refusal(), SessionJoinRefusal::Credential);
        spawn_ready = true;
        auto& again = Return(back);
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(again) || Failed(again); }));
        ASSERT_TRUE(Active(again)) << static_cast<int>(again.join->refusal());
        EXPECT_NE(again.player(), lost);
        EXPECT_EQ(world.avatars.size(), 2u);
        ExpectSame(again);
        again.join->Leave();
        ASSERT_NO_FATAL_FAILURE(Steps(5));
        events.clear();
        ExpectNoTrace();
    }
}

TEST_F(SessionJoinTest, AcknowledgingWithoutProgressIsAStall) {
    Start();
    spawn_ready = false;
    using Phase = SessionJoinPhase;
    for (const auto stage : {Phase::Transferring, Phase::CatchingUp}) {
        SCOPED_TRACE(static_cast<int>(stage));
        auto& client = Join();
        ASSERT_NO_FATAL_FAILURE(Until([&] { return client.join->phase() == stage; }));
        client.frozen = true;
        auto& raw = *client.sealed;
        for (std::uint64_t i = 0; i < config.limits.stall_ticks + 10; ++i) {
            (void)raw.SendFrame(stage == Phase::Transferring
                                    ? EncodeSessionPieceAck({1, 0})
                                    : EncodeSessionTickAck({1, client.world.tick, std::nullopt}));
            ASSERT_NO_FATAL_FAILURE(Step());
        }
        EXPECT_EQ(host->status().joining, 0u);
        EXPECT_EQ(host->status().last_refusal, SessionJoinRefusal::Timeout);
        ExpectNoTrace();
    }
}

TEST_F(SessionJoinTest, ASlowJoinThatMakesProgressIsNotStopped) {
    for (const std::size_t window : {8u, 1u}) {
        SCOPED_TRACE(window);
        config.limits.piece_window = window;
        world = {};
        world.padding = 10000;
        world.avatars[1] = {};
        encoding.reset();
        Start();
        auto& client = Join();
        const auto began = world.tick;
        // Long enough between two polls for the host to fall back to single pieces.
        client.frozen = true;
        while (client.join->phase() == SessionJoinPhase::Requesting ||
               client.join->phase() == SessionJoinPhase::Transferring) {
            ASSERT_FALSE(HasFailure());
            ASSERT_LT(world.tick - began, config.limits.join_ticks);
            client.join->Poll();
            ASSERT_NO_FATAL_FAILURE(Steps(60));
        }
        EXPECT_GT(world.tick - began, config.limits.stall_ticks);
        // A restore says nothing about its progress, so only the whole join is limited.
        client.restore_delay = static_cast<int>(config.limits.stall_ticks) * 2;
        client.frozen = false;
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client) || Failed(client); }));
        ASSERT_TRUE(Active(client)) << static_cast<int>(client.join->refusal());
        ExpectSame(client);
        client.join->Leave();
        ASSERT_NO_FATAL_FAILURE(Steps(5));
        clients.clear();
    }
}

TEST_F(SessionJoinTest, FailedAndTooSlowJoinsAreRefused) {
    checkpoint_fails = true;
    Start();
    auto& unlucky = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(unlucky); }));
    EXPECT_EQ(unlucky.join->refusal(), SessionJoinRefusal::CheckpointUnavailable);
    checkpoint_fails = false;
    ExpectNoTrace();

    // An avatar without a ready place waits, but not forever.
    spawn_ready = false;
    auto& waiting = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(waiting); }));
    EXPECT_EQ(waiting.join->refusal(), SessionJoinRefusal::Timeout);
    ExpectNoTrace();
    spawn_ready = true;

    auto& diverged = Join();
    diverged.corrupt = true;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(diverged); }));
    EXPECT_EQ(diverged.join->refusal(), SessionJoinRefusal::Diverged);
    ExpectNoTrace();
}

TEST_F(SessionJoinTest, ExpiredHistoryRestartsFromANewerCheckpoint) {
    config.limits.history_ticks = 40;
    Start();
    auto& client = Join();
    client.restore_delay = 90;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    EXPECT_EQ(client.player(), 2u);
    EXPECT_GE(checkpoints, 2);
    EXPECT_EQ(Count(SessionEventKind::Activate, 2), 1);
    EXPECT_LE(host->status().history_ticks, 40u);
    ExpectSame(client);

    auto& slow = Join();
    slow.restore_delay = 100000;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(slow); }));
    EXPECT_EQ(slow.join->refusal(), SessionJoinRefusal::HistoryExpired);
    EXPECT_EQ(world.avatars.size(), 2u);
    EXPECT_EQ(host->status().checkpoints, 0u);
}

TEST_F(SessionJoinTest, AFullSizeWorldArrivesWellInsideTheTickHistory) {
    config.limits = {.players = 4};
    world.padding = 80u * 1024u * 1024u;
    Start();
    auto& client = Join({.latency = 1});
    const auto began = world.tick;
    // The link keeps every frame, so forget the ones that are done with.
    Until([&] {
        client.link->sent[0].clear();
        return client.join->phase() == SessionJoinPhase::Restoring || Active(client);
    });
    EXPECT_LT(world.tick - began, config.limits.history_ticks / 2);
    Until([&] { return Active(client); });
    EXPECT_EQ(checkpoints, 1);
    EXPECT_EQ(client.restores, 1);
}

TEST_F(SessionJoinTest, AStalledTransferCannotFillTheSendQueue) {
    Start();
    world.padding = 400000;
    auto& client = Join();
    Until([&] { return client.join->phase() == SessionJoinPhase::Transferring; });
    client.frozen = true;
    client.link->sent[0].clear();
    Steps(static_cast<int>(config.limits.stall_ticks) + 5);
    const auto pieces = std::ranges::count_if(client.link->sent[0], [&](const auto& frame) {
        return frame.size() >= config.limits.piece_bytes;
    });
    const auto resends = config.limits.stall_ticks / config.limits.resend_ticks + 1;
    EXPECT_GT(pieces, 1);
    EXPECT_LE(static_cast<std::size_t>(pieces), config.limits.piece_window + resends);

    // The same count at the shipped sizes stays below the mark where a send waits.
    const SessionJoinLimits shipped;
    EXPECT_LT((shipped.piece_window + shipped.stall_ticks / shipped.resend_ticks + 1) *
                  (shipped.piece_bytes + 64),
              OutboundByteQueue::kDefaultHighWaterBytes);
}

TEST_F(SessionJoinTest, TheTransferWindowIsBounded) {
    config.limits.piece_window = kMaxJoinPieceWindow + 1;
    EXPECT_THROW(Start(), std::invalid_argument);
    config.limits.piece_window = 17;
    config.limits.piece_bytes = kMaxJoinPieceBytes;
    EXPECT_THROW(Start(), std::invalid_argument);
    config.limits.piece_window = 16;
    EXPECT_NO_THROW(Start());
}

TEST_F(SessionJoinTest, HistoryBytesAreBounded) {
    config.limits.history_bytes = 2000;
    Start();
    ASSERT_NO_FATAL_FAILURE(Steps(300));
    EXPECT_LE(host->status().history_bytes, 2000u);
    EXPECT_LT(host->status().history_ticks, 300u);
}

TEST_F(SessionJoinTest, InputIsHeldBrieflyAndStaleInputIsDropped) {
    config.limits.input_hold_ticks = 10;
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    EXPECT_FALSE(client.join->SendInput(std::vector<std::uint8_t>(kMaxSessionInputBytes + 1)));
    ASSERT_TRUE(client.join->SendInput(std::vector<std::uint8_t>{7}));
    ASSERT_NO_FATAL_FAILURE(Steps(9));
    const auto held = world.avatars.at(2).place;
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    const auto rest = world.avatars.at(2).place;
    EXPECT_NE(held, rest);
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    EXPECT_EQ(world.avatars.at(2).place, rest);

    auto& raw = *client.sealed;
    ASSERT_TRUE(raw.SendFrame(EncodeSessionInput({1, 1, {9}})));
    ASSERT_TRUE(raw.SendFrame(EncodeSessionInput({2, 5, {9}})));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    EXPECT_EQ(world.avatars.at(2).place, rest);
    EXPECT_EQ(host->status().ignored_inputs, 2u);
}

TEST_F(SessionJoinTest, ReturningPlayerReplaysTheRecordsItMissed) {
    Start();
    auto* client = &Join({.latency = 2});
    client->input = 5;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(*client); }));
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    auto used = ResumeOf(*client).credential;
    for (int round = 1; round <= 5; ++round) {
        SCOPED_TRACE(round);
        Break(*client);
        ASSERT_NO_FATAL_FAILURE(Steps(20 + round));
        EXPECT_TRUE(Failed(*client));
        EXPECT_TRUE(world.avatars.at(2).suspended);
        EXPECT_EQ(host->status().suspended, 1u);
        const auto place = world.avatars.at(2).place;
        ASSERT_NO_FATAL_FAILURE(Steps(10));
        EXPECT_EQ(world.avatars.at(2).place, place) << "a lost player has neutral input";

        client = &Return(*client, {.latency = 2});
        client->input = 5;
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(*client); }));
        EXPECT_EQ(client->player(), 2u);
        EXPECT_EQ(client->restores, 0);
        EXPECT_EQ(client->join->epoch(), static_cast<std::uint32_t>(round + 1));
        ASSERT_NO_FATAL_FAILURE(Steps(30));
        EXPECT_NE(world.avatars.at(2).place, place);
        ExpectOneAvatar(2, round);
        ExpectSame(*client);
        EXPECT_NE(std::exchange(used, ResumeOf(*client).credential), ResumeOf(*client).credential)
            << "every return brings a new credential";
    }
    EXPECT_EQ(checkpoints, 1);
    EXPECT_EQ(host->status().suspended, 0u);
}

// The client resets the prediction itself. Nobody else calls it here.
TEST_F(SessionJoinTest, EveryNewEpochResetsTheBoundPrediction) {
    namespace body = luminumbra::body;
    body::BodyState state;
    state.key = {body::BodyKind::Avatar, 7, 2};
    body::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes[0] = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    body::BodyRegistry group;
    ASSERT_TRUE(group.Add(body::BodyEntry(state, shapes)));
    const auto prediction = std::make_shared<BodyPrediction>(
        group, state.key, 1, [](std::uint64_t) { return BodyPredictionProxy{{1, 1, 1}, {}}; });

    Start();
    auto* client = &Join();
    client->join->BindPrediction(prediction);
    EXPECT_TRUE(prediction->suspended()) << "there is no avatar yet";
    for (std::uint32_t round = 1; round <= 3; ++round) {
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(*client); }));
        EXPECT_EQ(client->join->epoch(), round);
        EXPECT_EQ(prediction->owner().session_epoch, round);
        EXPECT_TRUE(prediction->suspended()) << "until a full correction of this epoch";
        Break(*client);
        ASSERT_NO_FATAL_FAILURE(Steps(5));
        client = &Return(*client);
        client->join->BindPrediction(prediction);
    }
}

TEST_F(SessionJoinTest, ReturningPlayerWithoutUsableHistoryGetsACheckpoint) {
    config.limits.history_ticks = 60;
    Start();
    auto& client = Join();
    client.input = 5;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(100));
    const auto place = world.avatars.at(2).place;
    auto& expired = Return(client);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(expired); }));
    EXPECT_EQ(expired.restores, 1);
    EXPECT_EQ(expired.world.avatars.at(2).place, place);
    ASSERT_NO_FATAL_FAILURE(Steps(30));
    ExpectOneAvatar(2, 1);
    ExpectSame(expired);

    // A process that lost its world only has its credential.
    Break(expired);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto resume = ResumeOf(expired);
    ASSERT_NE(resume.player, 0u);
    resume.completed_tick = resume.completed_hash = 0;
    auto& empty = Return(expired, resume);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(empty); }));
    EXPECT_EQ(empty.restores, 1);

    // A tick that the host has not reached is not believed.
    Break(empty);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    resume = ResumeOf(empty);
    resume.completed_tick = world.tick + 1000;
    resume.completed_hash = 0;
    auto& ahead = Return(empty, resume);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(ahead); }));
    EXPECT_EQ(ahead.restores, 1);
    ASSERT_NO_FATAL_FAILURE(Steps(30));
    ExpectOneAvatar(2, 3);
    ExpectSame(ahead);
}

// The world a player kept is wrong, with and without a hash that says so at once.
TEST_F(SessionJoinTest, ReturningPlayerWithAnotherWorldGetsACheckpoint) {
    for (const bool hashed : {true, false}) {
        SCOPED_TRACE(hashed);
        clients.clear();
        events.clear();
        world.avatars = {{1, {}}};
        config.completed_tick = world.tick;
        Start();
        auto& client = Join();
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
        ASSERT_NO_FATAL_FAILURE(
            Until([&] { return (ResumeOf(client).completed_hash != 0) == hashed; }));
        Break(client);
        ++client.world.mixed;
        auto resume = ResumeOf(client);
        if (hashed)
            resume.completed_hash = client.world.Hash();
        auto& back = Return(client, resume);
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
        EXPECT_EQ(back.restores, 1);
        ASSERT_NO_FATAL_FAILURE(Steps(30));
        ExpectOneAvatar(2, 1);
        ExpectSame(back);
    }
}

TEST_F(SessionJoinTest, LossAndReorderingOnlyDelayAReturn) {
    config.limits.resend_ticks = 6;
    config.limits.stall_ticks = SessionJoinLimits{}.stall_ticks;
    Start();
    auto* client = &Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(*client); }));
    for (std::uint64_t seed = 1; seed <= 12; ++seed) {
        SCOPED_TRACE(seed);
        Break(*client);
        ASSERT_NO_FATAL_FAILURE(Steps(10));
        client = &Return(*client, {.latency = 2, .jitter = 5, .drop_one_in = 5, .seed = seed});
        client->input = 3;
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(*client); }))
            << static_cast<int>(client->join->refusal());
        ASSERT_NO_FATAL_FAILURE(Steps(60));
        EXPECT_TRUE(Active(*client));
        ExpectOneAvatar(2, static_cast<int>(seed));
        ExpectSame(*client);
    }
}

TEST_F(SessionJoinTest, WrongCredentialsAndConfigurationsCannotReturn) {
    config.limits.players = 2;
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    const auto good = ResumeOf(client);
    auto wrong = good, unknown = good, blank = good;
    wrong.credential[31] ^= 1;
    unknown.player = 77;
    blank.player = 78;
    blank.credential = {};
    std::vector<Client*> refused;
    for (const auto& resume : {wrong, unknown, blank})
        refused.push_back(&Return(client, resume));
    auto& other = Return(client, good, {}, kFingerprint + 1);
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    for (const auto* attempt : refused)
        EXPECT_EQ(attempt->join->refusal(), SessionJoinRefusal::Credential);
    EXPECT_EQ(other.join->refusal(), SessionJoinRefusal::Incompatible);
    EXPECT_TRUE(Active(client)) << "a failed attempt must not touch the real player";
    ExpectOneAvatar(2, 0);

    // A lost player keeps its place against new players.
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& late = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(late); }));
    EXPECT_EQ(late.join->refusal(), SessionJoinRefusal::Full);
    auto& back = Return(client);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    ExpectOneAvatar(2, 1);
}

TEST_F(SessionJoinTest, NobodyOnTheWaySeesACredentialOrCanRepeatAReturn) {
    Start();
    player_identity = SessionCredential{5};
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    const auto first = ResumeOf(client);
    const auto carries = [](const Client& on, const auto& secret) {
        for (const auto& side : on.link->sent)
            for (const auto& frame : side)
                if (!std::ranges::search(frame, secret).empty())
                    return true;
        return false;
    };
    EXPECT_FALSE(carries(client, first.credential));
    EXPECT_FALSE(carries(client, PublicIdentity(*player_identity)));
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& back = Return(client);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    const auto second = ResumeOf(back);
    EXPECT_NE(second.credential, first.credential);
    EXPECT_GT(second.credential_number, first.credential_number);
    EXPECT_FALSE(carries(back, first.credential));
    EXPECT_FALSE(carries(back, second.credential));

    // The recorded return is of no use on another connection.
    auto copied = std::make_shared<LinkState>();
    LinkEnd thief(copied, 1);
    ASSERT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(copied, 0)));
    ASSERT_GE(back.link->sent[1].size(), 3u);
    for (std::size_t i = 0; i < 3; ++i)
        ASSERT_TRUE(thief.SendFrame(back.link->sent[1][i]));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    EXPECT_FALSE(copied->open[0]) << "the host closes a link with a frame it cannot open";
    EXPECT_TRUE(Active(back));
    ExpectOneAvatar(2, 1);
}

TEST_F(SessionJoinTest, ACredentialWorksOnlyOnce) {
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    const auto first = ResumeOf(client);
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& back = Return(client, first);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));

    for (const bool connected : {true, false}) {
        SCOPED_TRACE(connected);
        if (!connected) {
            Break(back);
            ASSERT_NO_FATAL_FAILURE(Steps(5));
        }
        auto& again = Return(client, first);
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(again); }));
        EXPECT_EQ(again.join->refusal(), SessionJoinRefusal::Credential);
        EXPECT_EQ(Active(back), connected);
        // Nor can it call itself the newer one.
        auto renamed = first;
        renamed.credential_number = ResumeOf(back).credential_number;
        auto& other = Return(client, renamed);
        ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(other); }));
        EXPECT_EQ(other.join->refusal(), SessionJoinRefusal::Credential);
    }
    auto& last = Return(back);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(last); }));
    ExpectOneAvatar(2, 2);
}

// Red: the host replaces the credential when it sends the new one, and the player is locked out.
TEST_F(SessionJoinTest, AnAnswerLostOnTheWayDoesNotLockThePlayerOut) {
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    const auto first = ResumeOf(client);
    for (int round = 0; round < 3; ++round) {
        Break(round == 0 ? client : *clients.back());
        ASSERT_NO_FATAL_FAILURE(Steps(5));
        auto& lost = Return(client, first);
        // It proves itself and then never hears the answer.
        Meet({&lost});
        host->Poll();
        lost.join->Poll();
        lost.frozen = true;
        ASSERT_NO_FATAL_FAILURE(Steps(5));
        EXPECT_EQ(host->status().joining, 1u);
    }
    Break(*clients.back());
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& back = Return(client, first);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    EXPECT_EQ(back.player(), 2u);
    ExpectOneAvatar(2, 1);
}

// Red: a host that a player visits passes the player's answers on to another host and takes its
// place there.
TEST_F(SessionJoinTest, AHostInBetweenCannotTakeThePlayersPlace) {
    config.world = {.seed = 7, .preset = "islands"};
    Start();
    player_identity = SessionCredential{5};
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    const auto resume = ResumeOf(client);
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(5));

    for (const bool returning : {true, false}) {
        SCOPED_TRACE(returning);
        Client victim;
        victim.link = std::make_shared<LinkState>();
        SessionJoinClientConfig settings;
        settings.fingerprint = kFingerprint;
        settings.rock_kit = kRockKit;
        settings.world = config.world;
        if (returning)
            settings.resume = resume;
        else
            settings.identity = player_identity;
        victim.join = std::make_unique<SessionJoinClient>(
            std::make_shared<LinkEnd>(victim.link, 1), settings, victim.Hooks());
        SessionLink inner(std::make_shared<LinkEnd>(victim.link, 0), SessionProofSide::Host);
        const auto outward = std::make_shared<LinkState>();
        const auto outer = Dial(outward);
        // It opens each frame and seals it again for the other side.
        const auto pass = [](SessionLink& from, SessionLink& to) {
            SessionFrame frame;
            std::vector<SessionJoinTag> tags;
            while (from.TryReceiveFrame(frame)) {
                tags.push_back(PeekSessionJoinTag(frame).value());
                EXPECT_TRUE(to.SendFrame(frame));
            }
            return tags;
        };
        victim.join->Poll();
        EXPECT_TRUE(pass(inner, *outer).empty()) << "only the opening";
        victim.join->Poll();
        EXPECT_EQ(pass(inner, *outer), std::vector{SessionJoinTag::Request});
        host->Poll();
        EXPECT_EQ(pass(*outer, inner), std::vector{SessionJoinTag::Challenge});
        victim.join->Poll();
        EXPECT_EQ(pass(inner, *outer),
                  std::vector{returning ? SessionJoinTag::Proof : SessionJoinTag::Signature});
        host->Poll();
        SessionFrame frame;
        SessionJoinRefusal refusal{};
        ASSERT_TRUE(outer->TryReceiveFrame(frame));
        ASSERT_TRUE(DecodeSessionJoinRefuse(frame, refusal));
        EXPECT_EQ(refusal, SessionJoinRefusal::Credential);
        EXPECT_EQ(host->status().joining, 0u);
    }
    player_world = {.seed = 8, .preset = "islands"};
    auto& lost = Return(client, resume);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(lost); }));
    EXPECT_EQ(lost.join->refusal(), SessionJoinRefusal::Credential) << "it prepared another world";
    player_world.reset();
    auto& back = Return(client, resume);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    ExpectOneAvatar(2, 1);
}

TEST_F(SessionJoinTest, AProofWithoutARequestIsRefused) {
    Start();
    const auto peer = Dial(std::make_shared<LinkState>());
    ASSERT_TRUE(peer->SendFrame(EncodeSessionProof({})));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    std::vector<std::uint8_t> frame;
    SessionJoinRefusal refusal{};
    ASSERT_TRUE(peer->TryReceiveFrame(frame));
    ASSERT_TRUE(DecodeSessionJoinRefuse(frame, refusal));
    EXPECT_EQ(refusal, SessionJoinRefusal::Protocol);
    ExpectNoTrace();
}

// Red: only the first frame was small, so a stranger could make the host hold 64 MiB.
TEST_F(SessionJoinTest, AStrangerCannotSendALargeFrame) {
    Start();
    const auto state = std::make_shared<LinkState>();
    const auto end = std::make_shared<LinkEnd>(state, 0);
    ASSERT_TRUE(host->AddConnection(end));
    ASSERT_TRUE(end->frame_limit.has_value());
    EXPECT_GE(Luminumbra::TestSupport::Value(end->frame_limit),
              kMaxSessionJoinRequestBytes + kSessionSealBytes);
    EXPECT_LT(Luminumbra::TestSupport::Value(end->frame_limit), 64u * 1024u);
    SessionLink peer(std::make_shared<LinkEnd>(state, 1), SessionProofSide::Player);
    peer.Greet();
    host->Poll();
    SessionFrame none;
    ASSERT_FALSE(peer.TryReceiveFrame(none));
    ASSERT_TRUE(peer.sealed());
    ASSERT_TRUE(peer.SendFrame(SessionFrame(Luminumbra::TestSupport::Value(end->frame_limit))));
    host->Poll();
    EXPECT_FALSE(state->open[0]);
    EXPECT_EQ(host->status().connections, 0u);
    ExpectNoTrace();
}

// There is no way to join over a link that is not encrypted.
TEST_F(SessionJoinTest, APlainRequestIsRefused) {
    Start();
    auto state = std::make_shared<LinkState>();
    LinkEnd peer(state, 1);
    ASSERT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(state, 0)));
    ASSERT_TRUE(peer.SendFrame(
        EncodeSessionJoinRequest({.fingerprint = kFingerprint, .rock_kit = kRockKit})));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    std::vector<std::uint8_t> frame;
    SessionJoinRefusal refusal{};
    ASSERT_TRUE(peer.TryReceiveFrame(frame));
    ASSERT_TRUE(DecodeSessionJoinRefuse(frame, refusal));
    EXPECT_EQ(refusal, SessionJoinRefusal::Protocol);
    ExpectNoTrace();
}

// Somebody else listens at the address of the host.
TEST_F(SessionJoinTest, AReturnChecksTheHostToo) {
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    const auto resume = ResumeOf(client);
    for (const bool returning : {true, false}) {
        SCOPED_TRACE(returning);
        Client victim;
        victim.link = std::make_shared<LinkState>();
        SessionJoinClientConfig settings;
        settings.fingerprint = kFingerprint;
        settings.rock_kit = kRockKit;
        settings.resume = resume;
        victim.join = std::make_unique<SessionJoinClient>(
            std::make_shared<LinkEnd>(victim.link, 1), settings, victim.Hooks());
        SessionLink impostor(std::make_shared<LinkEnd>(victim.link, 0), SessionProofSide::Host);
        SessionFrame frame;
        victim.join->Poll();
        ASSERT_FALSE(impostor.TryReceiveFrame(frame));
        victim.join->Poll();
        ASSERT_TRUE(impostor.TryReceiveFrame(frame));
        ASSERT_TRUE(impostor.SendFrame(EncodeSessionChallenge({})));
        ASSERT_TRUE(impostor.SendFrame(EncodeSessionJoinAccept({.attempt = 1,
                                                                .player = 2,
                                                                .returning = returning,
                                                                .base_tick = 1,
                                                                .checkpoint_bytes = 10,
                                                                .piece_bytes = 10})));
        victim.join->Poll();
        EXPECT_EQ(victim.join->refusal(),
                  returning ? SessionJoinRefusal::Credential : SessionJoinRefusal::Protocol);
        EXPECT_EQ(victim.restores, 0);
    }
}

TEST_F(SessionJoinTest, PublicPlaintextLinksNeedPermissionAtBothEnds) {
    const auto link = std::make_shared<LinkState>();
    link->public_plaintext = true;
    Client client;
    SessionJoinClientConfig settings;
    settings.fingerprint = kFingerprint;
    settings.rock_kit = kRockKit;
    const auto connect = [&] {
        client.join = std::make_unique<SessionJoinClient>(
            std::make_shared<LinkEnd>(link, 1), settings, client.Hooks());
    };
    connect();
    EXPECT_EQ(client.join->refusal(), SessionJoinRefusal::Unprotected);
    EXPECT_TRUE(link->sent[1].empty());

    link->open[1] = true;
    settings.allow_public_plaintext = true;
    Start();
    (void)host->AddConnection(std::make_shared<LinkEnd>(link, 0));
    connect();
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    client.join->Poll();
    EXPECT_EQ(client.join->refusal(), SessionJoinRefusal::Unprotected);
    ExpectNoTrace();

    config.limits.allow_public_plaintext = true;
    config.completed_tick = world.tick;
    Start();
    auto& state = *link;
    state = LinkState{};
    state.public_plaintext = true;
    ASSERT_TRUE(host->AddConnection(std::make_shared<LinkEnd>(link, 0)));
    connect();
    for (int i = 0; i < 400 && client.join->phase() != SessionJoinPhase::Active; ++i) {
        ASSERT_NO_FATAL_FAILURE(Step());
        state.Advance();
        client.join->Poll();
    }
    EXPECT_EQ(client.join->phase(), SessionJoinPhase::Active);
}

TEST(TcpAddressTest, OnlyPrivateRangesAreLocal) {
    const auto local = [](unsigned a, unsigned b, unsigned c, unsigned d) {
        return TcpTransport::IsLocalAddress(a << 24 | b << 16 | c << 8 | d);
    };
    EXPECT_TRUE(local(127, 0, 0, 1));
    EXPECT_TRUE(local(10, 255, 0, 1));
    EXPECT_TRUE(local(172, 16, 0, 1));
    EXPECT_TRUE(local(172, 31, 255, 255));
    EXPECT_TRUE(local(192, 168, 3, 4));
    EXPECT_TRUE(local(169, 254, 1, 1));
    EXPECT_FALSE(local(11, 0, 0, 1));
    EXPECT_FALSE(local(172, 15, 0, 1));
    EXPECT_FALSE(local(172, 32, 0, 1));
    EXPECT_FALSE(local(192, 169, 0, 1));
    EXPECT_FALSE(local(8, 8, 8, 8));
    EXPECT_FALSE(local(0, 0, 0, 0));
}

TEST_F(SessionJoinTest, ReturnReplacesAConnectionTheHostStillBelievesIn) {
    Start();
    auto& client = Join();
    client.input = 9;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    auto& back = Return(client);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_TRUE(Failed(client));
    ExpectOneAvatar(2, 1);

    // Input from before the return is stale, whatever its sequence number.
    const auto place = world.avatars.at(2).place;
    auto& raw = *back.sealed;
    ASSERT_TRUE(raw.SendFrame(EncodeSessionInput({1, 5000, {9}})));
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    EXPECT_EQ(world.avatars.at(2).place, place);
    EXPECT_EQ(host->status().ignored_inputs, 1u);
    ExpectSame(back);
}

TEST_F(SessionJoinTest, InterruptedReturnsKeepTheAvatarUntilTheTimeIsOver) {
    config.limits.reserve_ticks = 600;
    config.limits.history_ticks = 20;
    checkpoint_delay = 4;
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(40));
    auto resume = ResumeOf(client);
    using Phase = SessionJoinPhase;
    for (const auto stage : {Phase::Requesting, Phase::Transferring, Phase::CatchingUp}) {
        SCOPED_TRACE(static_cast<int>(stage));
        auto& attempt = Return(client, resume, {.latency = 1});
        ASSERT_NO_FATAL_FAILURE(Step());
        ASSERT_NO_FATAL_FAILURE(Until([&] { return attempt.join->phase() == stage; }));
        // An answer of the host brings the next credential, and using it ends the one before.
        const auto next = ResumeOf(attempt);
        resume.credential = next.credential;
        resume.credential_number = next.credential_number;
        Break(attempt);
        ASSERT_NO_FATAL_FAILURE(Steps(10));
        EXPECT_EQ(host->status().joining, 0u);
        EXPECT_EQ(host->status().checkpoints, 0u);
        EXPECT_EQ(world.avatars.size(), 2u);
        EXPECT_EQ(Count(SessionEventKind::Suspend, 2), 1);
        EXPECT_EQ(Count(SessionEventKind::Resume, 2), 0);
    }
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Count(SessionEventKind::Depart, 2) == 1; }, 600));
    EXPECT_EQ(world.avatars.size(), 1u);
    EXPECT_EQ(host->status().in_world, 0u);
    auto& late = Return(client, resume);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(late); }));
    EXPECT_EQ(late.join->refusal(), SessionJoinRefusal::Credential);
    // It had an avatar, so it does not quietly come back as somebody else.
    EXPECT_TRUE(late.join->resume().has_value());
}

TEST_F(SessionJoinTest, OnlyALostPlayerIsKept) {
    Start();
    auto& leaves = Join({.latency = 2});
    auto& removed = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(leaves) && Active(removed); }));
    leaves.join->Leave();
    EXPECT_FALSE(leaves.join->resume());
    host->Remove(removed.player());
    ASSERT_NO_FATAL_FAILURE(Steps(10));
    EXPECT_TRUE(Failed(leaves));
    EXPECT_TRUE(Failed(removed));
    EXPECT_EQ(world.avatars.size(), 1u);
    auto& back = Return(removed);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(back); }));
    EXPECT_EQ(back.join->refusal(), SessionJoinRefusal::Credential);

    // A silent player and one whose world goes wrong are lost, not removed.
    auto& silent = Join();
    auto& diverged = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(silent) && Active(diverged); }));
    silent.link->silent = true;
    diverged.corrupt = true;
    ASSERT_NO_FATAL_FAILURE(Steps(200));
    EXPECT_EQ(diverged.join->refusal(), SessionJoinRefusal::Diverged);
    EXPECT_EQ(host->status().suspended, 2u);
    EXPECT_EQ(world.avatars.size(), 3u);
    auto& mended = Return(diverged);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(mended); }));
    EXPECT_EQ(mended.restores, 1);
    ExpectOneAvatar(diverged.player(), 1);

    config.limits.reserve_ticks = 0;
    config.completed_tick = world.tick;
    world.avatars = {{1, {}}};
    Start();
    clients.clear();
    events.clear();
    auto& kept = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(kept); }));
    Break(kept);
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    EXPECT_EQ(world.avatars.size(), 1u);
}

// The host process ends and another one opens the saved world with the same secret.
TEST_F(SessionJoinTest, PlayersReturnToARestartedHost) {
    config.secret.emplace().fill(9);
    config.limits.restart_reserve_ticks = 400;
    Start();
    auto& left = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(left); }));
    left.join->Leave();
    ASSERT_NO_FATAL_FAILURE(Steps(3));
    auto& client = Join();
    auto& never = Join();
    client.input = 4;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client) && Active(never); }));
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    const auto player = client.player();
    const auto place = world.avatars.at(player).place;
    const auto resume = ResumeOf(client);

    config.saved = host->Save();
    EXPECT_EQ(config.saved.members.size(), 2u);
    for (const auto& member : config.saved.members)
        EXPECT_NE(member.salt, resume.credential) << "a save lets nobody in";
    config.completed_tick = world.tick;
    clients.clear();
    events.clear();
    Start();
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_TRUE(world.avatars.at(player).suspended);
    EXPECT_EQ(world.avatars.at(player).place, place);

    // Without the credential the place cannot be taken.
    auto wrong = resume;
    wrong.credential[0] ^= 1;
    auto& thief = Join({}, kFingerprint, wrong);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Failed(thief); }));
    EXPECT_EQ(thief.join->refusal(), SessionJoinRefusal::Credential);

    auto fresh = resume;
    fresh.completed_tick = fresh.completed_hash = 0;
    auto& back = Join({}, kFingerprint, fresh);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    EXPECT_EQ(back.player(), player);
    EXPECT_EQ(world.avatars.at(player).place, place);
    EXPECT_EQ(world.avatars.at(player).epoch, 2u);
    EXPECT_EQ(Count(SessionEventKind::Activate, player), 0);
    auto& other = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(other); }));
    EXPECT_EQ(other.player(), 5u) << "no id is given twice, also not that of a player that left";
    ExpectSame(back);

    // The place of the player that does not come is given up. The other has its normal time.
    Break(back);
    ASSERT_NO_FATAL_FAILURE(Steps(450));
    EXPECT_FALSE(world.avatars.contains(4));
    EXPECT_TRUE(world.avatars.contains(player));
}

SessionCredential Installation(std::uint8_t number) {
    SessionCredential secret{};
    secret.fill(number);
    return secret;
}

// Red: a player who starts the game again, or whose host moved, is a stranger to its own world.
TEST_F(SessionJoinTest, AnInstallationIsRecognisedWithoutItsCredential) {
    Start();
    const auto key = Installation(1);
    player_identity = key;
    auto& first = Join({.latency = 2});
    first.input = 5;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(first); }));
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    EXPECT_EQ(first.player(), 2u);
    const auto credential = ResumeOf(first).credential;
    for (const auto& side : first.link->sent)
        for (const auto& frame : side)
            EXPECT_TRUE(std::ranges::search(frame, key).empty()) << "the key is sent";
    Break(first);
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    EXPECT_TRUE(world.avatars.at(2).suspended);
    const auto place = world.avatars.at(2).place;

    auto& back = Join({.latency = 2});
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    EXPECT_EQ(back.player(), 2u);
    EXPECT_EQ(back.join->epoch(), 2u);
    EXPECT_EQ(back.world.avatars.at(2).place, place);
    EXPECT_NE(ResumeOf(back).credential, credential) << "it replaces the one that was lost";
    ExpectOneAvatar(2, 1);
    ExpectSame(back);

    // The recognised player goes on like any other.
    Break(back);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& resumed = Return(back);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(resumed); }));
    ExpectOneAvatar(2, 2);

    player_identity = Installation(2);
    auto& other = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(other); }));
    EXPECT_EQ(other.player(), 3u);
    resumed.join->Leave();
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    player_identity = Installation(1);
    auto& anew = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(anew); }));
    EXPECT_EQ(anew.player(), 4u) << "leaving gives the place up";
}

TEST_F(SessionJoinTest, ASecondCopyOfTheGamePlaysAsSomebodyElse) {
    Start();
    player_identity = Installation(1);
    auto& first = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(first); }));
    auto& second = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(second); }));
    EXPECT_TRUE(Active(first)) << "it must not lose its place to its own second copy";
    EXPECT_EQ(second.player(), 3u);

    // The place belongs to the first copy, however the two end.
    Break(second);
    Break(first);
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& back = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    EXPECT_EQ(back.player(), 2u);
}

TEST_F(SessionJoinTest, AnIdentityWithoutItsKeyIsRefused) {
    Start();
    player_identity = Installation(1);
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    Break(client);
    ASSERT_NO_FATAL_FAILURE(Steps(5));

    // Everybody who saw a request knows the identity. Only the key signs for it.
    const auto attempt = [&](const auto& answer) {
        const auto state = std::make_shared<LinkState>();
        const auto thief = Dial(state);
        SessionJoinRequest request{.fingerprint = kFingerprint, .rock_kit = kRockKit};
        request.identity = PublicIdentity(Installation(1));
        request.nonce.fill(4);
        EXPECT_TRUE(thief->SendFrame(EncodeSessionJoinRequest(request)));
        for (int i = 0; i < 3; ++i) {
            Step();
            state->Advance();
        }
        std::vector<std::uint8_t> frame;
        SessionNonce nonce{};
        EXPECT_TRUE(thief->TryReceiveFrame(frame));
        EXPECT_TRUE(DecodeSessionChallenge(frame, nonce));
        EXPECT_TRUE(thief->SendFrame(
            answer(request, SessionProofContext{thief->binding(), nonce, config.world})));
        for (int i = 0; i < 3; ++i) {
            Step();
            state->Advance();
        }
        SessionJoinRefusal refusal{};
        EXPECT_TRUE(thief->TryReceiveFrame(frame));
        EXPECT_TRUE(DecodeSessionJoinRefuse(frame, refusal));
        return refusal;
    };
    const auto signed_for = [&](std::uint8_t installation, const auto& change) {
        return attempt([&](const auto& request, SessionProofContext context) {
            change(context);
            return EncodeSessionSignature(
                SignSession(Installation(installation), request, context));
        });
    };
    using Context = SessionProofContext;
    EXPECT_EQ(signed_for(2, [](Context&) {}), SessionJoinRefusal::Credential);
    EXPECT_EQ(signed_for(1, [](Context& c) { c.nonce = {}; }), SessionJoinRefusal::Credential);
    EXPECT_EQ(signed_for(1, [](Context& c) { c.link = {}; }), SessionJoinRefusal::Credential);
    EXPECT_EQ(signed_for(1, [](Context& c) { ++c.world.seed; }), SessionJoinRefusal::Credential);
    EXPECT_EQ(attempt([](const auto&, const auto&) { return EncodeSessionSignature({}); }),
              SessionJoinRefusal::Credential);
    // Its player is still away, and nobody came back in its place.
    EXPECT_EQ(Count(SessionEventKind::Activate, 2), 1);
    EXPECT_EQ(Count(SessionEventKind::Suspend, 2), 1);
    EXPECT_EQ(Count(SessionEventKind::Resume, 2), 0);
    EXPECT_EQ(Count(SessionEventKind::Depart, 2), 0);
    EXPECT_EQ(host->status().joining, 0u);
}

TEST_F(SessionJoinTest, ARestartedHostRecognisesAnInstallation) {
    config.secret.emplace().fill(9);
    Start();
    player_identity = Installation(1);
    auto& client = Join();
    client.input = 4;
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(client); }));
    ASSERT_NO_FATAL_FAILURE(Steps(20));
    const auto place = world.avatars.at(2).place;
    config.saved = host->Save();
    ASSERT_EQ(config.saved.members.size(), 1u);
    EXPECT_EQ(config.saved.members[0].identity, PublicIdentity(Installation(1)));
    config.completed_tick = world.tick;
    clients.clear();
    events.clear();
    Start();
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    auto& back = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    EXPECT_EQ(back.player(), 2u);
    EXPECT_EQ(world.avatars.at(2).place, place);
    EXPECT_EQ(Count(SessionEventKind::Activate, 2), 0);
    ExpectSame(back);

    auto twice = config.saved.members[0];
    twice.player = config.saved.next_player++;
    config.saved.members.push_back(twice);
    EXPECT_THROW(Start(), std::invalid_argument) << "two places for one installation";
}

TEST_F(SessionJoinTest, ASaveDuringARejoinHoldsAnInstallationOnce) {
    config.secret.emplace().fill(9);
    Start();
    player_identity = Installation(1);
    auto& first = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(first); }));
    auto& second = Join();
    Meet({&second});
    host->Poll();
    second.join->Poll();
    // The host sees that the first one leaves and that the same player joins, before a tick.
    first.join->Leave();
    first.join->Poll();
    host->Poll();
    const auto between = host->Save();
    ASSERT_EQ(between.members.size(), 1u);
    EXPECT_TRUE(between.members[0].departing);
    EXPECT_EQ(between.members[0].identity, SessionIdentity{});

    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(second); }));
    EXPECT_EQ(second.player(), 3u);
    const auto after = host->Save();
    ASSERT_EQ(after.members.size(), 1u);
    EXPECT_EQ(after.members[0].identity, PublicIdentity(Installation(1)));
    config.completed_tick = world.tick;
    for (const auto& saved : {between, after}) {
        config.saved = saved;
        EXPECT_NO_THROW(Start());
    }
}

// The system gives no random bytes while this lives.
struct NoRandomBytes {
    NoRandomBytes() {
        Detail::SetSessionRandomForTests([](std::span<std::uint8_t>) { return false; });
    }
    ~NoRandomBytes() {
        Detail::SetSessionRandomForTests(nullptr);
    }
};

// Red: the exception left Poll and ended the host with everybody in it.
TEST_F(SessionJoinTest, ARefusalBeforeEncryptionCostsNoPlace) {
    spawn_ready = false;
    Start();
    auto& client = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return client.join->resume().has_value(); }));
    ASSERT_FALSE(ResumeOf(client).entered);

    SessionJoinClientConfig settings;
    settings.fingerprint = kFingerprint;
    settings.rock_kit = kRockKit;
    settings.resume = ResumeOf(client);
    settings.world = config.world;
    const auto run = [&](bool encrypted) {
        auto state = std::make_shared<LinkState>();
        SessionJoinClient join(std::make_shared<LinkEnd>(state, 1), settings, client.Hooks());
        SessionLink peer(std::make_shared<LinkEnd>(state, 0), SessionProofSide::Host);
        SessionFrame frame;
        join.Poll();
        if (encrypted) {
            EXPECT_FALSE(peer.TryReceiveFrame(frame));
            join.Poll();
            EXPECT_TRUE(peer.TryReceiveFrame(frame));
        }
        (void)peer.SendFrame(EncodeSessionJoinRefuse(SessionJoinRefusal::Credential, {}));
        join.Poll();
        EXPECT_EQ(join.refusal(), SessionJoinRefusal::Credential);
        EXPECT_EQ(join.forgotten(), encrypted);
        EXPECT_EQ(join.resume().has_value(), !encrypted);
    };
    run(false);
    run(true);
}

TEST_F(SessionJoinTest, AHostWithoutRandomBytesGoesOn) {
    Start();
    auto& playing = Join();
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(playing); }));

    auto& opening = Join();
    opening.join->Poll();
    {
        const NoRandomBytes none;
        EXPECT_NO_THROW(host->Poll());
    }
    opening.join->Poll();
    EXPECT_EQ(opening.join->refusal(), SessionJoinRefusal::Closed);

    // The challenge of a known player needs random bytes, and so does the place of a new one.
    for (const bool known : {true, false}) {
        SCOPED_TRACE(known);
        player_identity = known ? std::optional(Installation(1)) : std::nullopt;
        auto& asking = Join();
        Meet({&asking});
        {
            const NoRandomBytes none;
            EXPECT_NO_THROW(host->Poll());
        }
        asking.join->Poll();
        EXPECT_EQ(asking.join->refusal(), SessionJoinRefusal::Busy) << "it can try again";
    }
    player_identity.reset();
    ASSERT_NO_FATAL_FAILURE(Steps(5));
    EXPECT_TRUE(Active(playing));

    // The same on the side of a returning player, which must not lose its way back.
    const auto resume = ResumeOf(playing);
    Break(playing);
    Client* failed = nullptr;
    {
        const NoRandomBytes none;
        failed = &Return(playing);
    }
    EXPECT_EQ(failed->join->refusal(), SessionJoinRefusal::Busy);
    EXPECT_EQ(ResumeOf(*failed).credential, resume.credential);
    auto& back = Return(*failed);
    ASSERT_NO_FATAL_FAILURE(Until([&] { return Active(back); }));
    EXPECT_EQ(back.player(), playing.player());
}

TEST_F(SessionJoinTest, SavedPlayersThatCannotBeRightAreRefused) {
    Start();
    EXPECT_TRUE(host->Save().members.empty()) << "nothing can return without a secret";
    config.saved = {5, {{2, 1, false, false, {}}}};
    EXPECT_THROW(Start(), std::invalid_argument);
    config.secret.emplace().fill(9);
    for (const auto& saved :
         {SessionSavedMembers{1, {}},
          SessionSavedMembers{5, {{1, 1, false, false, {}}}},
          SessionSavedMembers{5, {{3, 1, false, false, {}, {}, 0}}},
          SessionSavedMembers{
              5, {{3, 1, false, false, {}, {}, std::numeric_limits<std::uint32_t>::max()}}},
          SessionSavedMembers{5, {{5, 1, false, false, {}}}},
          SessionSavedMembers{5, {{3, 1, false, false, {}}, {3, 1, false, false, {}}}},
          SessionSavedMembers{5, {{3, 1, false, false, {}}, {2, 1, false, false, {}}}}}) {
        config.saved = saved;
        EXPECT_THROW(Start(), std::invalid_argument);
    }
    config.saved = {1000, {}};
    for (std::uint64_t player = 2; player < 2 + kMaxSessionPlayers; ++player)
        config.saved.members.push_back({player, 1, false, false, {}});
    EXPECT_THROW(Start(), std::invalid_argument);
}

// A client's memory follows the bytes that arrived, not the length the host announced.
TEST_F(SessionJoinTest, ClientChecksWhatTheHostSends) {
    const auto run = [](const auto& talk) {
        auto client = std::make_unique<Client>();
        client->link = std::make_shared<LinkState>();
        SessionJoinClientConfig settings;
        settings.checkpoint_bytes = 5000;
        client->join = std::make_unique<SessionJoinClient>(
            std::make_shared<LinkEnd>(client->link, 1), settings, client->Hooks());
        SessionLink peer(std::make_shared<LinkEnd>(client->link, 0), SessionProofSide::Host);
        SessionFrame request;
        client->join->Poll();
        EXPECT_FALSE(peer.TryReceiveFrame(request));
        client->join->Poll();
        EXPECT_TRUE(peer.TryReceiveFrame(request));
        talk(peer);
        client->join->Poll();
        return client;
    };
    SessionJoinAccept accept{
        .attempt = 1, .player = 2, .base_tick = 1, .checkpoint_bytes = 5000, .piece_bytes = 10};
    const std::vector<std::uint8_t> ten(10), nine(9);
    auto client = run([&](SessionLink& peer) {
        (void)peer.SendFrame(EncodeSessionJoinAccept(accept));
        (void)peer.SendFrame(EncodeSessionJoinPiece(1, 0, ten));
        (void)peer.SendFrame(EncodeSessionJoinPiece(1, 5, ten));
        (void)peer.SendFrame(EncodeSessionJoinPiece(7, 1, ten));
    });
    EXPECT_EQ(client->join->phase(), SessionJoinPhase::Transferring);
    EXPECT_EQ(client->join->staged_bytes(), 10u);
    client = run([&](SessionLink& peer) {
        (void)peer.SendFrame(EncodeSessionJoinAccept(accept));
        (void)peer.SendFrame(EncodeSessionJoinPiece(1, 0, nine));
    });
    EXPECT_EQ(client->join->refusal(), SessionJoinRefusal::Protocol);
    accept.checkpoint_bytes = 10;
    client = run([&](SessionLink& peer) {
        (void)peer.SendFrame(EncodeSessionJoinAccept(accept));
        (void)peer.SendFrame(EncodeSessionJoinPiece(1, 0, ten));
    });
    EXPECT_EQ(client->join->refusal(), SessionJoinRefusal::Protocol) << "wrong digest";
    EXPECT_EQ(client->restores, 0);
    accept.checkpoint_bytes = 5001;
    client = run([&](SessionLink& peer) { (void)peer.SendFrame(EncodeSessionJoinAccept(accept)); });
    EXPECT_EQ(client->join->refusal(), SessionJoinRefusal::Protocol);
    // Nothing to continue: this client never had a world.
    accept.checkpoint_bytes = accept.piece_bytes = 0;
    client = run([&](SessionLink& peer) { (void)peer.SendFrame(EncodeSessionJoinAccept(accept)); });
    EXPECT_EQ(client->join->refusal(), SessionJoinRefusal::Protocol);
    client = run([](SessionLink& peer) { (void)peer.SendFrame({0x7F, 0, 0}); });
    EXPECT_EQ(client->join->refusal(), SessionJoinRefusal::Protocol);
}

TEST(SessionJoinPauseTest, OnlyALateHostWithAJoiningPlayerWaits) {
    using namespace std::chrono_literals;
    EXPECT_EQ(SessionJoinPause(0, 5ms, 40ms), 0ns);
    EXPECT_EQ(SessionJoinPause(1, 0ms, 40ms), 0ns);
    EXPECT_EQ(SessionJoinPause(1, -5ms, 40ms), 0ns);
    EXPECT_EQ(SessionJoinPause(1, 5ms, 40ms), 40ms);
    // One slow tick, such as a save, does not stop the world for as long again.
    EXPECT_EQ(SessionJoinPause(1, 5ms, 3s), 100ms);
}

TEST(SessionJoinPatienceTest, ALostLinkGetsItsRetryAfterALongLoad) {
    using namespace std::chrono_literals;
    const SessionJoinPatience::Time start{};
    SessionJoinPatience patience(start, 180s);
    EXPECT_FALSE(patience.Expired(start + 179s));
    EXPECT_TRUE(patience.Expired(start + 180s));
    // The load showed no progress for longer than the window before the link was lost.
    patience.Lost(start + 500s);
    EXPECT_FALSE(patience.Expired(start + 679s));
    // The host is gone: further losses do not extend the window.
    patience.Lost(start + 600s);
    EXPECT_TRUE(patience.Expired(start + 680s));
    // Progress earns the next loss a whole window again.
    patience.Progress(start + 650s);
    patience.Lost(start + 800s);
    EXPECT_FALSE(patience.Expired(start + 979s));
    EXPECT_TRUE(patience.Expired(start + 980s));
}

TEST(SessionJoinPatienceTest, ALoadThatGetsFurtherIsProgress) {
    using std::chrono::seconds;
    using Phase = SessionJoinPhase;
    const SessionJoinPatience::Time start{};
    SessionJoinPatience patience(start, seconds(180));
    // A transfer longer than the window, then a restore.
    patience.Loading(start + seconds(170), Phase::Transferring, 1000);
    patience.Loading(start + seconds(340), Phase::Transferring, 2000);
    patience.Loading(start + seconds(510), Phase::Restoring, 2000);
    EXPECT_FALSE(patience.Expired(start + seconds(689)));
    // Staying where it is does not count.
    patience.Loading(start + seconds(600), Phase::Restoring, 2000);
    EXPECT_TRUE(patience.Expired(start + seconds(690)));

    // The retry after a lost link loads again from the start.
    patience.Lost(start + seconds(700));
    patience.Loading(start + seconds(870), Phase::Transferring, 1000);
    EXPECT_FALSE(patience.Expired(start + seconds(1049)));
    // A host that keeps dropping the link cannot start the load over for ever.
    patience.Lost(start + seconds(900));
    patience.Loading(start + seconds(1000), Phase::Transferring, 1000);
    EXPECT_TRUE(patience.Expired(start + seconds(1050)));
}

TEST_F(SessionJoinTest, RefusesLimitsOutsideTheProtocol) {
    const auto good = config;
    for (const auto& spoil : {+[](SessionJoinHostConfig& c) { c.limits.players = 65; },
                              +[](SessionJoinHostConfig& c) { c.host_players = 5; },
                              +[](SessionJoinHostConfig& c) { c.first_player = 0; },
                              +[](SessionJoinHostConfig& c) { c.limits.piece_bytes = 1u << 20; },
                              +[](SessionJoinHostConfig& c) {
                                  c.limits.checkpoint_bytes = kMaxJoinCheckpointBytes + 1;
                              }}) {
        config = good;
        spoil(config);
        EXPECT_THROW(Start(), std::invalid_argument);
    }
    config = good;
    Start();
    const std::vector<SessionInput> foreign{{2, {}}};
    EXPECT_THROW((void)host->BeginTick(foreign), std::invalid_argument);
}

TEST_F(SessionJoinTest, RefusedSpawnDefersActivationAndHostAdvancesToNextTick) {
    spawn_ready = false;
    Start();
    auto& client = Join();
    Steps(60);
    EXPECT_FALSE(Active(client));
    EXPECT_EQ(host->status().in_world, 0u);
    const auto while_waiting = world.tick;
    Steps(2);
    EXPECT_EQ(world.tick, while_waiting + 2);

    spawn_ready = true;
    Until([&] { return Active(client); });
    EXPECT_EQ(host->status().in_world, 1u);

    // Under the kept custody model a departure never refuses; the host advances cleanly.
    client.join->Leave();
    Steps(10);
    EXPECT_EQ(host->status().in_world, 0u);
    EXPECT_EQ(host->status().suspended, 0u);
    const auto after_leave = world.tick;
    Steps(2);
    EXPECT_EQ(world.tick, after_leave + 2);
}
} // namespace
