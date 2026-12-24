#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Mods {

// Detached signature in the root of a mod package. It signs every other file, and is the
// same for a folder and for an archive. See docs/mod-signing.md for the format.
inline constexpr std::string_view kSignatureFileName = "mod.signature.json";
// Files are hashed from one owned buffer. Larger files cannot be signed.
inline constexpr std::uint64_t kMaxSignedFileBytes = 256U * 1024U * 1024U;

using SigningKey = std::array<std::uint8_t, 32>;      // Ed25519 private seed (RFC 8032)
using SignerPublicKey = std::array<std::uint8_t, 32>; // Ed25519 public key

enum class SignatureState {
    Unsigned,   // no signature file; the package may still be used, labelled as unsigned
    UnknownKey, // intact, but signed by a key that the caller does not trust
    Trusted,    // intact, and signed by one of the caller's trusted keys
    Invalid     // changed after signing, malformed or unreadable: always refuse
};

struct SignedFile {
    std::string path; // UTF-8, '/' separated, relative to the package root
    std::uint64_t size = 0;
    std::string sha256;
};

struct PackageSignature {
    SignatureState state = SignatureState::Invalid;
    std::string public_key;        // lowercase hex; empty if unsigned or malformed
    std::vector<SignedFile> files; // sorted by path; only for UnknownKey and Trusted
};

struct PackageFiles; // ModArchive.h

// Reads the whole package, a folder or an archive. The result describes the bytes read by
// this call: a caller that opens a file later must compare it with the digest in `files`.
// No key is built in.
[[nodiscard]] PackageSignature VerifyPackage(const std::filesystem::path& root,
                                             std::span<const SignerPublicKey> trusted_keys);
[[nodiscard]] PackageSignature VerifyPackage(const PackageFiles& package,
                                             std::span<const SignerPublicKey> trusted_keys);

// Returns the signature document for the package's present files, ignoring any old
// signature file. Writes nothing. Throws if the package cannot be read or signed.
[[nodiscard]] std::string SignPackage(const std::filesystem::path& root, const SigningKey& key);
[[nodiscard]] std::string SignPackage(const PackageFiles& package, const SigningKey& key);

// Exactly 64 lowercase or uppercase hex digits.
[[nodiscard]] bool ParseKeyHex(std::string_view text, std::array<std::uint8_t, 32>& key);
[[nodiscard]] SignerPublicKey PublicKeyFor(const SigningKey& key);
[[nodiscard]] std::string KeyHex(const SignerPublicKey& key);
// Clears key material in a way that the compiler keeps.
void WipeKey(std::span<char> bytes) noexcept;
void WipeKey(SigningKey& key) noexcept;

} // namespace Luminumbra::Mods
