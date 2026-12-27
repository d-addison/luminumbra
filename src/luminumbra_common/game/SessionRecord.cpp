#include "SessionRecord.h"
#include "ItemCatalogue.h"

#include "../core/IntegerPrimitives.h"
#include "../net/SessionProof.h"
#include "../world/PlayerAvatar.h"
#include "SessionActions.h"

#include <algorithm>
#include <array>
#include <concepts>
#include <optional>
#include <utility>
#include <vector>

namespace Luminumbra::world {
namespace {
// Both versions name the layout of the action bytes inside: 3 and 4 carry the whole item state.
// The versions before them (2 and 3) are still read, and their items have no cell.
constexpr std::uint32_t kVersion = 3;
constexpr std::uint32_t kPreviousVersion = 2;
// The saved inventory layout is independent of the checkpoint's simulation rules.
constexpr std::uint32_t kInventoryVersion = 4;
constexpr std::uint32_t kPreviousInventoryVersion = 3;
constexpr std::size_t kMemberBytes = 8 + 4 + 1 + std::tuple_size_v<Net::SessionCredential> +
                                     std::tuple_size_v<Net::SessionIdentity> + 4;
constexpr std::size_t kMaxBytes = 4 + 8 + 4 + 8 + 4 + Net::kMaxSessionPlayers * kMemberBytes + 4 +
                                  World::SessionRoster::kMaxStateBytes + 4 +
                                  SessionActions::kMaxStateBytes + 8;
constexpr std::string_view kDigits = "0123456789abcdef";
constexpr std::uint8_t kSuspended = 1;
constexpr std::uint8_t kDeparting = 2;

template<std::unsigned_integral T>
void Put(std::string& out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<char>((value >> (8 * i)) & 255u));
}

// Every read says whether the bytes were there.
class Reader {
public:
    explicit Reader(std::string_view bytes)
        : m_bytes(bytes) {}

    template<std::unsigned_integral T>
    [[nodiscard]] bool Get(T& value) {
        std::string_view bytes;
        if (!Take(sizeof(T), bytes))
            return false;
        std::uint64_t wide = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            wide |= std::uint64_t{static_cast<std::uint8_t>(bytes[i])} << (8 * i);
        value = static_cast<T>(wide);
        return true;
    }
    [[nodiscard]] bool Take(std::size_t size, std::string_view& bytes) {
        if (size > m_bytes.size())
            return false;
        bytes = m_bytes.substr(0, size);
        m_bytes.remove_prefix(size);
        return true;
    }
    [[nodiscard]] bool Text(std::size_t limit, std::string& text) {
        std::uint32_t size = 0;
        std::string_view bytes;
        if (!Get(size) || size > limit || !Take(size, bytes))
            return false;
        text = bytes;
        return true;
    }
    [[nodiscard]] bool done() const {
        return m_bytes.empty();
    }

private:
    std::string_view m_bytes;
};

std::uint64_t Digest(std::string_view bytes) {
    return Core::Fnv1a64(bytes.data(), bytes.size(), Core::kFnv1a64StandardBasis);
}

// Tells two secrets apart without telling anything else about them.
std::array<std::uint8_t, 8> HostMark(const Net::SessionCredential& secret) {
    constexpr std::array<std::uint8_t, 4> kLabel{'h', 'o', 's', 't'};
    const auto full = Net::HmacSha256(secret, kLabel);
    std::array<std::uint8_t, 8> mark{};
    std::copy_n(full.begin(), mark.size(), mark.begin());
    return mark;
}

int Nibble(char digit) {
    const auto at = kDigits.find(digit);
    return at == std::string_view::npos ? -1 : static_cast<int>(at);
}

std::optional<std::string> FromHex(std::string_view text) {
    if (text.size() % 2 != 0 || text.size() / 2 > kMaxBytes)
        return std::nullopt;
    std::string bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int high = Nibble(text[i]);
        const int low = Nibble(text[i + 1]);
        if (high < 0 || low < 0)
            return std::nullopt;
        bytes.push_back(static_cast<char>(high * 16 + low));
    }
    return bytes;
}

std::string Finish(std::string bytes) {
    Put(bytes, Digest(bytes));
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const char byte : bytes) {
        text += kDigits[static_cast<std::uint8_t>(byte) >> 4];
        text += kDigits[static_cast<std::uint8_t>(byte) & 15];
    }
    return text;
}

bool ReadMembers(Reader& in, Net::SessionSavedMembers& members) {
    std::uint32_t count = 0;
    if (!in.Get(members.next_player) || !in.Get(count) || count > Net::kMaxSessionPlayers)
        return false;
    members.members.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Net::SessionSavedMember member;
        std::uint8_t flags = 0;
        std::string_view salt;
        std::string_view identity;
        if (!in.Get(member.player) || !in.Get(member.epoch) || !in.Get(flags) ||
            flags > (kSuspended | kDeparting) || !in.Take(member.salt.size(), salt) ||
            !in.Take(member.identity.size(), identity) || !in.Get(member.credential_number))
            return false;
        member.suspended = (flags & kSuspended) != 0;
        member.departing = (flags & kDeparting) != 0;
        for (std::size_t at = 0; at < salt.size(); ++at)
            member.salt[at] = static_cast<std::uint8_t>(salt[at]);
        for (std::size_t at = 0; at < identity.size(); ++at)
            member.identity[at] = static_cast<std::uint8_t>(identity[at]);
        members.members.push_back(member);
    }
    return true;
}
} // namespace

std::string EncodeSessionRecord(const SessionRecord& record, const Net::SessionCredential& secret) {
    if (record.roster.size() > World::SessionRoster::kMaxStateBytes ||
        record.actions.size() > SessionActions::kMaxStateBytes ||
        record.members.members.size() > Net::kMaxSessionPlayers)
        return {};
    std::string bytes;
    Put(bytes, kVersion);
    for (const auto byte : HostMark(secret))
        Put(bytes, byte);
    Put(bytes, record.own);
    Put(bytes, record.members.next_player);
    Put(bytes, static_cast<std::uint32_t>(record.members.members.size()));
    for (const auto& member : record.members.members) {
        Put(bytes, member.player);
        Put(bytes, member.epoch);
        Put(bytes,
            static_cast<std::uint8_t>((member.suspended ? kSuspended : 0) |
                                      (member.departing ? kDeparting : 0)));
        for (const auto byte : member.salt)
            Put(bytes, byte);
        for (const auto byte : member.identity)
            Put(bytes, byte);
        Put(bytes, member.credential_number);
    }
    for (const auto* part : {&record.roster, &record.actions}) {
        Put(bytes, static_cast<std::uint32_t>(part->size()));
        bytes += *part;
    }
    return Finish(std::move(bytes));
}

std::string EncodeSessionInventory(const SessionRecord& record) {
    if (record.roster.empty() || record.roster.size() > World::SessionRoster::kMaxStateBytes ||
        record.actions.empty() || record.actions.size() > SessionActions::kMaxStateBytes) {
        return {};
    }
    std::string bytes;
    Put(bytes, kInventoryVersion);
    Put(bytes, static_cast<std::uint32_t>(record.roster.size()));
    bytes += record.roster;
    Put(bytes, static_cast<std::uint32_t>(record.actions.size()));
    bytes += record.actions;
    return Finish(std::move(bytes));
}

bool DecodeSessionInventory(std::string_view text, SessionRecord& record) {
    const auto bytes = FromHex(text);
    if (!bytes || bytes->size() < 8) {
        return false;
    }
    Reader in(*bytes);
    std::uint32_t version = 0;
    std::uint64_t digest = 0;
    SessionRecord inventory;
    if (!in.Get(version) ||
        (version != kInventoryVersion && version != kPreviousInventoryVersion) ||
        !in.Text(World::SessionRoster::kMaxStateBytes, inventory.roster) ||
        !in.Text(SessionActions::kMaxStateBytes, inventory.actions) || inventory.roster.empty() ||
        inventory.actions.empty() || !in.Get(digest) || !in.done() ||
        digest != Digest(std::string_view(*bytes).substr(0, bytes->size() - 8))) {
        return false;
    }
    if (version == kPreviousInventoryVersion && !SessionActions::UpgradeSaved(inventory.actions)) {
        return false;
    }
    record = std::move(inventory);
    return true;
}

namespace {
bool ReadRecord(std::string_view text, SessionRecord& next, std::array<std::uint8_t, 8>& host) {
    const auto bytes = FromHex(text);
    if (!bytes || bytes->size() < 8) {
        return false;
    }
    const auto body = std::string_view(*bytes).substr(0, bytes->size() - 8);
    std::uint64_t digest = 0;
    Reader tail(std::string_view(*bytes).substr(body.size()));
    if (!tail.Get(digest) || digest != Digest(body)) {
        return false;
    }

    Reader in(body);
    std::uint32_t version = 0;
    std::string_view mark;
    if (!in.Get(version) || (version != kVersion && version != kPreviousVersion) ||
        !in.Take(host.size(), mark)) {
        return false;
    }
    std::ranges::transform(mark, host.begin(), [](char byte) {
        return static_cast<std::uint8_t>(byte);
    });
    if (!in.Get(next.own) || !ReadMembers(in, next.members) ||
        !in.Text(World::SessionRoster::kMaxStateBytes, next.roster) ||
        !in.Text(SessionActions::kMaxStateBytes, next.actions) || !in.done()) {
        return false;
    }
    // An action state may be empty (nobody has acted); anything else is in the layout that the
    // version names.
    return version == kVersion || next.actions.empty() ||
           SessionActions::UpgradeSaved(next.actions);
}
} // namespace

bool AdmitSessionRecord(std::string_view text,
                        std::string& error,
                        bool adopting_players,
                        const luminumbra::game::ItemCatalogue* items) {
    SessionRecord record;
    std::array<std::uint8_t, 8> mark{};
    SessionActions actions;
    if (!ReadRecord(text, record, mark) ||
        (!record.actions.empty() && !actions.RestoreSaved(record.actions))) {
        error = "The saved record of the session players is damaged";
        return false;
    }
    // Current hosts can still write action history here when nobody carries anything.
    if (!adopting_players && actions.HasItems()) {
        error = "This save contains legacy inline session inventory and needs host adoption.";
        return false;
    }
    if (!actions.CheckItems([&](const GroundObject& item) {
            return luminumbra::game::AdmitsItemType(items, item.type);
        })) {
        error = "Saved-input admission refused: unknown carried item type.";
        return false;
    }
    return true;
}

bool AdmitSessionRecord(std::string_view text,
                        const luminumbra::game::ItemCatalogue* items,
                        std::string& error) {
    return AdmitSessionRecord(text, error, false, items);
}
SessionRecordStatus DecodeSessionRecord(std::string_view text,
                                        const Net::SessionCredential& secret,
                                        SessionRecord& record,
                                        SessionRecord* abandoned) {
    SessionRecord next;
    std::array<std::uint8_t, 8> mark{};
    if (!ReadRecord(text, next, mark)) {
        return SessionRecordStatus::Damaged;
    }
    if (mark != HostMark(secret)) {
        if (abandoned) {
            *abandoned = {};
            abandoned->roster = std::move(next.roster);
            abandoned->actions = std::move(next.actions);
        }
        return SessionRecordStatus::OtherHost;
    }
    record = std::move(next);
    return SessionRecordStatus::Ok;
}

} // namespace Luminumbra::world
