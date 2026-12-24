#include "ModSignature.h"

#include "authoring/PrefabDigest.h"
#include "vfs/ContentVfs.h"

#include <monocypher-ed25519.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Mods {
namespace {
using nlohmann::json;

constexpr std::string_view kSchema = "luminumbra.mod.signature.v1";
constexpr std::uint64_t kMaxSignatureBytes = 4096;
using SignatureBytes = std::array<std::uint8_t, 64>;

int HexDigit(char digit) {
    if (digit >= '0' && digit <= '9') {
        return digit - '0';
    }
    if (digit >= 'a' && digit <= 'f') {
        return digit - 'a' + 10;
    }
    if (digit >= 'A' && digit <= 'F') {
        return digit - 'A' + 10;
    }
    return -1;
}

bool ParseHex(std::string_view text, std::span<std::uint8_t> bytes) {
    if (text.size() != bytes.size() * 2) {
        return false;
    }
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        const int high = HexDigit(text[index * 2]);
        const int low = HexDigit(text[index * 2 + 1]);
        if (high < 0 || low < 0) {
            return false;
        }
        bytes[index] = static_cast<std::uint8_t>(high * 16 + low);
    }
    return true;
}

std::string Hex(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        text += digits[byte >> 4U];
        text += digits[byte & 15U];
    }
    return text;
}

std::vector<std::uint8_t> ReadFile(Filesystem::VerifiedFileInput& input, std::uint64_t limit) {
    if (input.size() > limit) {
        throw std::runtime_error("mod package file is too large to sign");
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(input.size()));
    const auto buffer = std::make_unique<std::array<char, 65536>>();
    while (const auto count = input.read(*buffer)) {
        if (count > input.size() - bytes.size()) {
            throw std::runtime_error("mod package file grew while reading");
        }
        bytes.insert(bytes.end(), buffer->data(), buffer->data() + count);
    }
    if (bytes.size() != input.size()) {
        throw std::runtime_error("mod package file changed while reading");
    }
    return bytes;
}

// ContentVfs refuses links and unsafe names, and bounds the inventory.
std::vector<SignedFile> Inventory(const Vfs::ContentVfs& vfs) {
    std::vector<SignedFile> files;
    std::vector<std::string> directories{std::string()};
    while (!directories.empty()) {
        const auto directory = std::move(directories.back());
        directories.pop_back();
        const auto entries = directory.empty() ? vfs.ListDirectory() : vfs.ListDirectory(directory);
        for (const auto& entry : entries) {
            auto path = directory.empty() ? entry.name : directory + '/' + entry.name;
            if (entry.directory) {
                directories.push_back(std::move(path));
                continue;
            }
            if (path == kSignatureFileName) {
                continue;
            }
            const auto input = vfs.Open(path);
            if (!input || path.find('\n') != path.npos) {
                throw std::runtime_error("mod package file cannot be signed");
            }
            const auto bytes = ReadFile(*input, kMaxSignedFileBytes);
            files.push_back({std::move(path), bytes.size(), Authoring::Detail::Sha256(bytes)});
        }
    }
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
        return Vfs::Utf8ByteLess{}(left.path, right.path);
    });
    return files;
}

// The schema line separates these signatures from any other use of the same key.
std::string SignedMessage(const std::vector<SignedFile>& files) {
    std::string message(kSchema);
    message += '\n';
    for (const auto& file : files) {
        message += file.sha256 + ' ' + std::to_string(file.size) + ' ' + file.path + '\n';
    }
    return message;
}

const std::uint8_t* Bytes(const std::string& text) {
    return reinterpret_cast<const std::uint8_t*>(text.data());
}

bool ParseDocument(const std::vector<std::uint8_t>& bytes,
                   SignerPublicKey& key,
                   SignatureBytes& signature) {
    const auto document = json::parse(bytes, nullptr, false);
    if (!document.is_object() || document.size() != 3) {
        return false;
    }
    const auto text = [&document](const char* name) {
        const auto found = document.find(name);
        return found != document.end() && found->is_string() ? found->get<std::string>()
                                                             : std::string();
    };
    return text("schema") == kSchema && ParseHex(text("public_key"), key) &&
           ParseHex(text("signature"), signature);
}
} // namespace

PackageSignature VerifyPackage(const std::filesystem::path& root,
                               std::span<const SignerPublicKey> trusted_keys) {
    PackageSignature result;
    try {
        Vfs::ContentVfs vfs;
        vfs.AddMount(root, Vfs::ContentResidency::SimData);
        const auto input = vfs.Open(kSignatureFileName);
        if (!input) {
            result.state = SignatureState::Unsigned;
            return result;
        }
        SignerPublicKey key{};
        SignatureBytes signature{};
        if (!ParseDocument(ReadFile(*input, kMaxSignatureBytes), key, signature)) {
            return result;
        }
        result.public_key = KeyHex(key);
        auto files = Inventory(vfs);
        const auto message = SignedMessage(files);
        if (crypto_ed25519_check(signature.data(), key.data(), Bytes(message), message.size()) !=
            0) {
            return result;
        }
        result.files = std::move(files);
        const bool trusted =
            std::find(trusted_keys.begin(), trusted_keys.end(), key) != trusted_keys.end();
        result.state = trusted ? SignatureState::Trusted : SignatureState::UnknownKey;
    } catch (const std::exception&) {
        return {}; // Invalid: an unreadable package proves nothing.
    }
    return result;
}

std::string SignPackage(const std::filesystem::path& root, const SigningKey& key) {
    Vfs::ContentVfs vfs;
    vfs.AddMount(root, Vfs::ContentResidency::SimData);
    const auto message = SignedMessage(Inventory(vfs));
    SigningKey seed = key; // Monocypher wipes the seed that it is given.
    std::array<std::uint8_t, 64> secret{};
    SignerPublicKey public_key{};
    crypto_ed25519_key_pair(secret.data(), public_key.data(), seed.data());
    SignatureBytes signature{};
    crypto_ed25519_sign(signature.data(), secret.data(), Bytes(message), message.size());
    crypto_wipe(secret.data(), secret.size());
    const json document{
        {"schema", kSchema}, {"public_key", KeyHex(public_key)}, {"signature", Hex(signature)}};
    return document.dump(2) + '\n';
}

bool ParseKeyHex(std::string_view text, std::array<std::uint8_t, 32>& key) {
    return ParseHex(text, key);
}

SignerPublicKey PublicKeyFor(const SigningKey& key) {
    SigningKey seed = key;
    std::array<std::uint8_t, 64> secret{};
    SignerPublicKey public_key{};
    crypto_ed25519_key_pair(secret.data(), public_key.data(), seed.data());
    crypto_wipe(secret.data(), secret.size());
    return public_key;
}

std::string KeyHex(const SignerPublicKey& key) {
    return Hex(key);
}

void WipeKey(std::span<char> bytes) noexcept {
    crypto_wipe(bytes.data(), bytes.size());
}

void WipeKey(SigningKey& key) noexcept {
    crypto_wipe(key.data(), key.size());
}

} // namespace Luminumbra::Mods
