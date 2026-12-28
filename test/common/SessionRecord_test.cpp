// What a saved world remembers about its players, and the secret their credentials come from.

#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/game/SessionActions.h"
#include "luminumbra_common/game/SessionRecord.h"
#include "luminumbra_common/net/SessionProof.h"
#include "luminumbra_server/HostSecret.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

namespace {
namespace fs = std::filesystem;
namespace Net = Luminumbra::Net;
using Luminumbra::Server::OpenHostSecret;
using Luminumbra::world::DecodeSessionInventory;
using Luminumbra::world::DecodeSessionRecord;
using Luminumbra::world::EncodeSessionInventory;
using Luminumbra::world::EncodeSessionRecord;
using Luminumbra::world::SessionActions;
using Luminumbra::world::SessionRecord;
using Luminumbra::world::SessionRecordStatus;

Net::SessionCredential Secret(std::uint8_t first) {
    Net::SessionCredential secret{};
    secret.fill(7);
    secret[0] = first;
    return secret;
}

SessionRecord Example() {
    SessionRecord record;
    record.own = 1;
    record.roster = std::string("ros\0ter", 7);
    record.actions = "actions";
    record.members.next_player = 9;
    record.members.members = {{3, 4, true, false, Secret(1), Secret(3), 6},
                              {8, 1, false, true, Secret(2)}};
    return record;
}

TEST(SessionRecordTest, KeepsEverything) {
    const auto text = EncodeSessionRecord(Example(), Secret(5));
    SessionRecord read;
    ASSERT_EQ(DecodeSessionRecord(text, Secret(5), read), SessionRecordStatus::Ok);
    EXPECT_EQ(read.own, 1u);
    EXPECT_EQ(read.roster, Example().roster);
    EXPECT_EQ(read.actions, "actions");
    EXPECT_EQ(read.members.next_player, 9u);
    ASSERT_EQ(read.members.members.size(), 2u);
    const auto& first = read.members.members[0];
    EXPECT_EQ(first.player, 3u);
    EXPECT_EQ(first.epoch, 4u);
    EXPECT_TRUE(first.suspended);
    EXPECT_FALSE(first.departing);
    EXPECT_EQ(first.salt, Secret(1));
    EXPECT_EQ(first.identity, Secret(3));
    EXPECT_EQ(first.credential_number, 6u);
    EXPECT_TRUE(read.members.members[1].departing);
    EXPECT_EQ(read.members.members[1].identity, Net::SessionIdentity{});
}

TEST(SessionRecordTest, AnotherHostAndDamageAreToldApart) {
    const auto text = EncodeSessionRecord(Example(), Secret(5));
    SessionRecord read;
    read.own = 77;
    EXPECT_EQ(DecodeSessionRecord(text, Secret(6), read), SessionRecordStatus::OtherHost);
    for (std::size_t size = 0; size < text.size(); ++size)
        ASSERT_EQ(DecodeSessionRecord(text.substr(0, size), Secret(5), read),
                  SessionRecordStatus::Damaged)
            << size;
    for (std::size_t at = 0; at < text.size(); ++at) {
        auto changed = text;
        changed[at] = changed[at] == '0' ? '1' : '0';
        ASSERT_EQ(DecodeSessionRecord(changed, Secret(5), read), SessionRecordStatus::Damaged)
            << at;
    }
    EXPECT_EQ(DecodeSessionRecord(text + "00", Secret(5), read), SessionRecordStatus::Damaged);
    EXPECT_EQ(DecodeSessionRecord(std::string(std::size_t{64} << 20, '0'), Secret(5), read),
              SessionRecordStatus::Damaged);
    EXPECT_EQ(read.own, 77u) << "a refused record changes nothing";
}

// The first layout had no identity, and the second no credential number.
std::string OldRecord(std::size_t members, bool identity) {
    std::string bytes;
    const auto put = [&](std::uint64_t value, std::size_t size) {
        for (std::size_t i = 0; i < size; ++i)
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 255u));
    };
    const auto text = [&](std::string_view part) {
        put(part.size(), 4);
        bytes += part;
    };
    put(1, 4);
    constexpr std::array<std::uint8_t, 4> kHost{'h', 'o', 's', 't'};
    const auto mark = Net::HmacSha256(Secret(5), kHost);
    bytes.append(mark.begin(), mark.begin() + 8);
    put(1, 4);
    put(9, 8);
    put(members, 4);
    for (std::size_t i = 0; i < members; ++i) {
        put(3 + i, 8);
        put(4, 4);
        put(0, 1);
        bytes.append(32, 'a');
        if (identity)
            bytes.append(32, 'b');
    }
    text(std::string_view("ros\0ter", 7));
    text("actions");
    put(Luminumbra::Core::Fnv1a64(
            bytes.data(), bytes.size(), Luminumbra::Core::kFnv1a64StandardBasis),
        8);
    std::string hex;
    for (const char byte : bytes) {
        hex += "0123456789abcdef"[static_cast<std::uint8_t>(byte) >> 4];
        hex += "0123456789abcdef"[static_cast<std::uint8_t>(byte) & 15];
    }
    return hex;
}

TEST(SessionRecordTest, CustodyOtherHostCanRecoverLegacyInventoryWithoutMembership) {
    const auto original = Example();
    const auto bytes = EncodeSessionRecord(original, Secret(5));
    SessionRecord returning;
    SessionRecord inventory;
    EXPECT_EQ(DecodeSessionRecord(bytes, Secret(6), returning, &inventory),
              SessionRecordStatus::OtherHost);
    EXPECT_TRUE(returning.roster.empty());
    EXPECT_TRUE(returning.members.members.empty());
    EXPECT_TRUE(inventory.members.members.empty());
    EXPECT_EQ(inventory.roster, original.roster);
    EXPECT_EQ(inventory.actions, original.actions);
}

TEST(SessionRecordTest, AnOlderFormatIsRefusedAsAWhole) {
    for (const bool identity : {false, true}) {
        for (const std::size_t members : {1u, 2u, 7u}) {
            SessionRecord read;
            read.own = 77;
            EXPECT_EQ(DecodeSessionRecord(OldRecord(members, identity), Secret(5), read),
                      SessionRecordStatus::Damaged)
                << members << identity;
            EXPECT_EQ(read.own, 77u);
            EXPECT_TRUE(read.members.members.empty());
        }
    }
    // Any other version is refused before its bytes are read.
    auto text = EncodeSessionRecord(Example(), Secret(5));
    std::string bytes;
    for (std::size_t i = 0; i < text.size(); i += 2)
        bytes.push_back(static_cast<char>(std::stoi(text.substr(i, 2), nullptr, 16)));
    bytes.resize(bytes.size() - 8);
    ++bytes[3];
    const auto digest = Luminumbra::Core::Fnv1a64(
        bytes.data(), bytes.size(), Luminumbra::Core::kFnv1a64StandardBasis);
    for (std::size_t i = 0; i < 8; ++i)
        bytes.push_back(static_cast<char>((digest >> (8 * i)) & 255u));
    text.clear();
    for (const char byte : bytes) {
        text += "0123456789abcdef"[static_cast<std::uint8_t>(byte) >> 4];
        text += "0123456789abcdef"[static_cast<std::uint8_t>(byte) & 15];
    }
    SessionRecord read;
    EXPECT_EQ(DecodeSessionRecord(text, Secret(5), read), SessionRecordStatus::Damaged);
}

std::string FromHex(const std::string& text) {
    std::string bytes;
    for (std::size_t i = 0; i < text.size(); i += 2)
        bytes.push_back(static_cast<char>(std::stoi(text.substr(i, 2), nullptr, 16)));
    return bytes;
}

// The same record or inventory as an older host wrote it: one version lower, and the action
// state that closes it in the layout of that version. The check at the end is made again.
std::string AsOlder(const std::string& text,
                    std::uint8_t version,
                    std::size_t current_actions,
                    const std::string& older_actions) {
    auto bytes = FromHex(text);
    bytes.resize(bytes.size() - 8 - 4 - current_actions);
    bytes[0] = static_cast<char>(version);
    for (std::size_t i = 0; i < 4; ++i)
        bytes.push_back(static_cast<char>((older_actions.size() >> (8 * i)) & 255u));
    bytes += older_actions;
    const auto digest = Luminumbra::Core::Fnv1a64(
        bytes.data(), bytes.size(), Luminumbra::Core::kFnv1a64StandardBasis);
    for (std::size_t i = 0; i < 8; ++i)
        bytes.push_back(static_cast<char>((digest >> (8 * i)) & 255u));
    std::string out;
    for (const char byte : bytes) {
        out += "0123456789abcdef"[static_cast<std::uint8_t>(byte) >> 4];
        out += "0123456789abcdef"[static_cast<std::uint8_t>(byte) & 15];
    }
    return out;
}

// One player who carries nothing and one item that waits, before items had a serial or a cell.
std::string OlderActions() {
    std::string bytes(
        12 + SessionActions::kPreviousPlayerBytes + SessionActions::kPreviousItemBytes, '\0');
    bytes[8] = 1;
    return bytes;
}

TEST(SessionRecordTest, RecordsAndInventoriesFromBeforeCellsOpenWithNoCell) {
    const auto older = OlderActions();
    std::string expected(12 + SessionActions::kPlayerBytes + SessionActions::kItemBytes, '\0');
    expected[8] = 1;
    auto record = Example();
    record.actions = expected;

    const auto current = EncodeSessionRecord(record, Secret(5));
    SessionRecord read;
    ASSERT_EQ(DecodeSessionRecord(current, Secret(5), read), SessionRecordStatus::Ok);
    EXPECT_EQ(read.actions, expected);
    read = {};
    const auto before = AsOlder(current, 2, expected.size(), older);
    ASSERT_EQ(DecodeSessionRecord(before, Secret(5), read), SessionRecordStatus::Ok);
    EXPECT_EQ(read.actions, expected) << "the layout that the version names is converted";
    EXPECT_EQ(read.roster, record.roster);
    EXPECT_EQ(read.members.members.size(), 2u);
    // The current version names the current layout: older bytes under it are never guessed.
    SessionRecord mislabelled;
    ASSERT_EQ(
        DecodeSessionRecord(AsOlder(current, 3, expected.size(), older), Secret(5), mislabelled),
        SessionRecordStatus::Ok);
    SessionActions restored;
    EXPECT_FALSE(restored.RestoreSaved(mislabelled.actions));

    for (const auto& damaged :
         {older.substr(0, older.size() - 1), older + '\0', older.substr(0, 11), [&] {
              auto forged = older;
              forged[8] = 127;
              return forged;
          }()}) {
        SessionRecord untouched;
        untouched.own = 77;
        EXPECT_EQ(DecodeSessionRecord(
                      AsOlder(current, 2, expected.size(), damaged), Secret(5), untouched),
                  SessionRecordStatus::Damaged);
        EXPECT_EQ(untouched.own, 77u);
    }

    SessionRecord inventory;
    inventory.roster = Example().roster;
    inventory.actions = expected;
    const auto text = EncodeSessionInventory(inventory);
    ASSERT_FALSE(text.empty());
    SessionRecord loaded;
    ASSERT_TRUE(DecodeSessionInventory(AsOlder(text, 3, expected.size(), older), loaded));
    EXPECT_EQ(loaded.actions, expected);
    EXPECT_EQ(loaded.roster, inventory.roster);
    loaded = {};
    EXPECT_FALSE(DecodeSessionInventory(AsOlder(text, 2, expected.size(), older), loaded))
        << "two layouts back is no layout at all";
    EXPECT_FALSE(DecodeSessionInventory(
        AsOlder(text, 3, expected.size(), older.substr(0, older.size() - 1)), loaded));
    EXPECT_FALSE(DecodeSessionInventory(AsOlder(text, 3, expected.size(), older + '\0'), loaded));
    EXPECT_TRUE(loaded.actions.empty()) << "a refused inventory changes nothing";
}

TEST(SessionRecordTest, TooManyPlayersAreNotWritten) {
    auto record = Example();
    record.members.members.resize(Net::kMaxSessionPlayers + 1);
    EXPECT_EQ(EncodeSessionRecord(record, Secret(5)), "");
}

TEST(HostSecretTest, StaysTheSameAndADamagedOneIsKept) {
    const auto folder = Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_host_key_");
    const auto file = folder / "saves" / "session_host.key";
    Net::SessionCredential first{};
    Net::SessionCredential again{};
    std::string error;
    ASSERT_TRUE(OpenHostSecret(file, first, error)) << error;
    EXPECT_NE(first, Net::SessionCredential{});
#if !defined(_WIN32)
    const auto closed = fs::perms::owner_read | fs::perms::owner_write;
    EXPECT_EQ(fs::status(file).permissions(), closed);
    fs::permissions(file, closed | fs::perms::group_read | fs::perms::others_read);
#endif
    ASSERT_TRUE(OpenHostSecret(file, again, error)) << error;
    EXPECT_EQ(first, again);
#if !defined(_WIN32)
    EXPECT_EQ(fs::status(file).permissions(), closed) << "a copied key is closed again";
#endif

    for (const std::string& damaged : {std::string(), std::string(31, 'a'), std::string(33, 'a')}) {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << damaged;
        error.clear();
        EXPECT_FALSE(OpenHostSecret(file, again, error));
        EXPECT_NE(error.find("session_host.key"), std::string::npos) << error;
        std::ifstream in(file, std::ios::binary);
        EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), damaged);
    }
    std::error_code ignored;
    fs::remove_all(folder, ignored);
}
} // namespace
