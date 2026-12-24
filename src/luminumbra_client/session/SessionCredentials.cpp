#include "SessionCredentials.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <system_error>
#include <utility>

namespace Luminumbra::Client {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t kMaxFileBytes = 4096;
constexpr std::string_view kDigits = "0123456789abcdef";

std::string Hex(const Net::SessionCredential& bytes) {
    std::string text;
    for (const auto byte : bytes) {
        text += kDigits[byte >> 4];
        text += kDigits[byte & 15];
    }
    return text;
}

bool FromHex(std::string_view text, Net::SessionCredential& bytes) {
    if (text.size() != bytes.size() * 2)
        return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto digit = kDigits.find(text[i]);
        if (digit == std::string_view::npos)
            return false;
        auto& byte = bytes[i / 2];
        byte = static_cast<std::uint8_t>((byte << 4) | digit);
    }
    return true;
}
} // namespace

SessionCredentials::SessionCredentials(fs::path directory)
    : m_directory(std::move(directory)) {}

fs::path SessionCredentials::PathOf(std::string_view server) const {
    // The file repeats the whole name, so two servers with one hash are told apart.
    std::uint64_t hash = 14695981039346656037ull;
    for (const char c : server)
        hash = (hash ^ static_cast<std::uint8_t>(c)) * 1099511628211ull;
    char name[32];
    std::snprintf(name, sizeof name, "%016llx.json", static_cast<unsigned long long>(hash));
    return m_directory / name;
}

std::optional<Net::SessionResume> SessionCredentials::Load(std::string_view server) const {
    std::ifstream file(PathOf(server), std::ios::binary);
    if (!file)
        return std::nullopt;
    std::array<char, kMaxFileBytes + 1> buffer;
    file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto size = static_cast<std::size_t>(file.gcount());
    if (size > kMaxFileBytes)
        return std::nullopt;
    const auto json =
        nlohmann::json::parse(buffer.data(), buffer.data() + size, nullptr, /*exceptions=*/false);
    if (!json.is_object())
        return std::nullopt;
    const auto text = [&json](const char* key) {
        const auto found = json.find(key);
        return found != json.end() && found->is_string() ? found->get<std::string>()
                                                         : std::string();
    };
    const auto player = text("player");
    Net::SessionResume resume;
    const auto [end, error] =
        std::from_chars(player.data(), player.data() + player.size(), resume.player);
    if (text("schema") != "1" || text("server") != server || error != std::errc{} ||
        end != player.data() + player.size() || resume.player == 0 ||
        !FromHex(text("credential"), resume.credential))
        return std::nullopt;
    resume.entered = true;
    return resume;
}

bool SessionCredentials::Save(std::string_view server, const Net::SessionResume& resume) const {
    std::error_code error;
    fs::create_directories(m_directory, error);
    if (error)
        return false;
    fs::permissions(m_directory, fs::perms::owner_all, fs::perm_options::replace, error);
    const auto path = PathOf(server);
    auto draft = path;
    draft += ".new";
    fs::remove(draft, error);
    {
        // Closed to others while it is still empty.
        std::ofstream file(draft, std::ios::binary);
        if (!file)
            return false;
        fs::permissions(draft,
                        fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace,
                        error);
        if (!error)
            file << nlohmann::json{{"schema", "1"},
                                   {"server", server},
                                   {"player", std::to_string(resume.player)},
                                   {"credential", Hex(resume.credential)}}
                        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
                 << '\n';
        file.close();
        if (error || !file) {
            fs::remove(draft, error);
            return false;
        }
    }
    fs::rename(draft, path, error);
    if (!error)
        return true;
    std::error_code ignored;
    fs::remove(draft, ignored);
    return false;
}

void SessionCredentials::Forget(std::string_view server) const {
    std::error_code error;
    fs::remove(PathOf(server), error);
}

} // namespace Luminumbra::Client
