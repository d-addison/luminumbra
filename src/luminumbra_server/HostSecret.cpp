#include "HostSecret.h"

#include "luminumbra_common/net/SessionProof.h"

#include <array>
#include <fstream>
#include <system_error>

namespace Luminumbra::Server {
namespace {
namespace fs = std::filesystem;

bool Read(const fs::path& file, Net::SessionCredential& secret) {
    // One byte more than the secret shows a file that is too long.
    std::array<char, std::tuple_size_v<Net::SessionCredential> + 1> bytes{};
    std::ifstream in(file, std::ios::binary);
    in.read(bytes.data(), bytes.size());
    if (in.bad() || in.gcount() != static_cast<std::streamsize>(secret.size()))
        return false;
    for (std::size_t i = 0; i < secret.size(); ++i)
        secret[i] = static_cast<std::uint8_t>(bytes[i]);
    return true;
}

bool Write(const fs::path& file, const Net::SessionCredential& secret) {
    std::error_code error;
    fs::create_directories(file.parent_path(), error);
    auto draft = file;
    draft += ".new";
    fs::remove(draft, error);
    {
        std::ofstream out(draft, std::ios::binary);
        if (!out)
            return false;
        // Closed to others while it is still empty.
        fs::permissions(draft,
                        fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace,
                        error);
        if (!error) {
            for (const auto byte : secret)
                out.put(static_cast<char>(byte));
        }
        out.close();
        if (error || !out) {
            fs::remove(draft, error);
            return false;
        }
    }
    fs::rename(draft, file, error);
    if (!error)
        return true;
    std::error_code ignored;
    fs::remove(draft, ignored);
    return false;
}
} // namespace

bool OpenHostSecret(const fs::path& file, Net::SessionCredential& secret, std::string& error) {
    std::error_code failure;
    const bool exists = fs::exists(file, failure);
    if (exists && Read(file, secret)) {
        // A copy or a restored backup can be open to others.
        fs::permissions(file,
                        fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace,
                        failure);
        return true;
    }
    if (exists || failure) {
        error = "The host key " + file.filename().string() +
                " cannot be read. Remove it to host again. Players of your worlds then return "
                "as new players";
        return false;
    }
    secret = Net::MakeSessionSecret();
    if (Write(file, secret))
        return true;
    error = "The host key " + file.filename().string() + " cannot be written";
    return false;
}

} // namespace Luminumbra::Server
