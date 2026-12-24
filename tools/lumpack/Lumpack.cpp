#include "Lumpack.h"

#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/mods/ModDependencySolver.h"
#include "luminumbra_common/mods/ModSignature.h"
#include "luminumbra_common/vfs/ContentVfs.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Luminumbra::Lumpack {
namespace {
namespace mods = luminumbra::mods;
using nlohmann::json;
using Vfs::ContentResidency;
using Vfs::ContentVfs;

struct Diagnostic {
    std::string path;
    std::string code;
    std::string message;
};

void AddDiagnostic(std::vector<Diagnostic>& diagnostics,
                   const std::string& path,
                   std::string_view code,
                   std::string_view message) {
    // At most one diagnostic per package, plus one solver diagnostic. Bound
    // parser/solver text as well as the engine's existing manifest/path limits.
    diagnostics.push_back({path, std::string(code), std::string(message.substr(0, 1024))});
}

bool ReadPackage(const std::filesystem::path& root,
                 std::vector<Diagnostic>& diagnostics,
                 mods::ModPackage& package) {
    std::string path;
    std::string_view stage = "content";
    try {
        if (root.native().size() > 32767) {
            AddDiagnostic(diagnostics, {}, "content", "content directory path exceeds bounds");
            return false;
        }
        path = Filesystem::GenericUtf8PathString(root);
        ContentVfs vfs;
        // Discover the manifest through the same guarded inventory as content.
        // Residency is checked after parsing, before accepting this package.
        vfs.AddMount(root, ContentResidency::SimData);
        stage = "manifest_read";
        auto input = vfs.Open("mod.json");
        if (!input) {
            AddDiagnostic(diagnostics, path, "manifest_missing", "mod.json is required");
            return false;
        }
        if (input->size() > mods::kMaxManifestBytes) {
            AddDiagnostic(diagnostics, path, "manifest_size", "mod.json exceeds 65536 bytes");
            return false;
        }
        std::string bytes;
        std::array<char, 65536> buffer{}; // VerifiedFileInput's fixed 64 KiB read buffer.
        // Partial reads and growth are bounded by kMaxManifestBytes, including
        // work before parsing. Size and bytes come from this same owning reader.
        for (;;) {
            const auto count = input->read(buffer);
            if (count == 0) {
                break;
            }
            if (count > mods::kMaxManifestBytes - bytes.size()) {
                AddDiagnostic(diagnostics, path, "manifest_size", "mod.json exceeds 65536 bytes");
                return false;
            }
            bytes.append(buffer.data(), count);
        }
        if (bytes.size() != input->size()) {
            AddDiagnostic(
                diagnostics, path, "manifest_read", "mod.json size changed while reading");
            return false;
        }
        std::string error;
        if (!mods::ModManifest::Parse(bytes, package.manifest, error)) {
            AddDiagnostic(diagnostics, path, "manifest", error);
            return false;
        }
        if (package.manifest.tier == mods::ModTier::ClientCosmetic) {
            stage = "content";
            ContentVfs cosmetic;
            cosmetic.AddMount(root, ContentResidency::ClientCosmetic);
        }
        return true;
    } catch (const std::exception&) {
        // Filesystem exception text and the first rejected inventory entry can
        // vary by platform/enumeration order. Publish a stable stage diagnostic.
        AddDiagnostic(diagnostics, path, stage, "content directory or manifest read refused");
        return false;
    }
}

int Emit(std::vector<Diagnostic>& diagnostics,
         const std::vector<std::string>& order,
         int status,
         std::ostream& output) {
    const Vfs::Utf8ByteLess less;
    std::sort(diagnostics.begin(), diagnostics.end(), [&less](const auto& left, const auto& right) {
        if (left.path != right.path) {
            return less(left.path, right.path);
        }
        if (left.code != right.code) {
            return less(left.code, right.code);
        }
        return less(left.message, right.message);
    });
    auto messages = json::array();
    for (const auto& diagnostic : diagnostics) {
        messages.push_back({{"code", diagnostic.code},
                            {"message", diagnostic.message},
                            {"path", diagnostic.path}});
    }
    const json result{{"diagnostics", messages}, {"load_order", order}, {"valid", status == 0}};
    // Escape non-ASCII independently of the console's active code page.
    output << result.dump(-1, ' ', true, json::error_handler_t::replace) << '\n';
    output.flush();
    return output ? status : 1;
}

// An unsigned package is still valid. One that changed after signing never is.
bool CheckSignature(const std::filesystem::path& root, std::vector<Diagnostic>& diagnostics) {
    if (Mods::VerifyPackage(root, {}).state != Mods::SignatureState::Invalid) {
        return true;
    }
    AddDiagnostic(diagnostics,
                  Filesystem::GenericUtf8PathString(root),
                  "signature",
                  "package changed after it was signed, or its signature is malformed");
    return false;
}

// The author creates and keeps this file: 64 hex digits, then at most one line end.
Mods::SigningKey ReadSigningKey(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::array<char, 67> buffer{};
    input.read(buffer.data(), buffer.size());
    std::string_view text(buffer.data(), static_cast<std::size_t>(input.gcount()));
    if (text.ends_with('\n')) {
        text.remove_suffix(1);
    }
    if (text.ends_with('\r')) {
        text.remove_suffix(1);
    }
    Mods::SigningKey key{};
    const bool valid = Mods::ParseKeyHex(text, key);
    Mods::WipeKey(buffer);
    if (!valid) {
        Mods::WipeKey(key);
        throw std::invalid_argument("signing key file must hold exactly 64 hex digits");
    }
    return key;
}

// A key inside the package would be published together with it.
bool IsInside(const std::filesystem::path& file, const std::filesystem::path& root) {
    const auto canonical_root = std::filesystem::canonical(root);
    for (auto parent = std::filesystem::canonical(file).parent_path();;
         parent = parent.parent_path()) {
        if (std::filesystem::equivalent(parent, canonical_root)) {
            return true;
        }
        if (parent == parent.parent_path()) {
            return false;
        }
    }
}

void WriteSignature(const std::filesystem::path& root, std::string_view document) {
    const auto target = root / Filesystem::PathFromUtf8(Mods::kSignatureFileName);
    auto temporary = target;
    temporary += ".tmp";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file << document;
    file.close();
    std::error_code error;
    if (file) {
        std::filesystem::rename(temporary, target, error);
    }
    if (!file || error) {
        std::filesystem::remove(temporary, error);
        throw std::runtime_error("signature file cannot be written");
    }
}

int EmitSignature(const Mods::PackageSignature& signature, bool valid, std::ostream& output) {
    std::string_view state = "invalid";
    switch (signature.state) {
        case Mods::SignatureState::Unsigned:
            state = "unsigned";
            break;
        case Mods::SignatureState::UnknownKey:
            state = "unknown_key";
            break;
        case Mods::SignatureState::Trusted:
            state = "trusted";
            break;
        case Mods::SignatureState::Invalid:
            break;
    }
    const json result{{"public_key", signature.public_key}, {"signature", state}, {"valid", valid}};
    output << result.dump() << '\n';
    output.flush();
    return output && valid ? 0 : 1;
}

int Sign(const std::filesystem::path& root,
         const std::filesystem::path& key_path,
         std::ostream& output) {
    std::vector<Diagnostic> diagnostics;
    mods::ModPackage package;
    if (!ReadPackage(root, diagnostics, package)) {
        return Emit(diagnostics, {}, 1, output);
    }
    try {
        if (IsInside(key_path, root)) {
            throw std::invalid_argument("signing key file must be outside the package");
        }
        auto key = ReadSigningKey(key_path);
        const auto public_key = Mods::PublicKeyFor(key);
        std::string document;
        try {
            document = Mods::SignPackage(root, key);
        } catch (...) {
            Mods::WipeKey(key);
            throw;
        }
        Mods::WipeKey(key);
        WriteSignature(root, document);
        // Report what a reader of the package will see, not what was meant to be written.
        const std::array<Mods::SignerPublicKey, 1> trusted{public_key};
        const auto signature = Mods::VerifyPackage(root, trusted);
        return EmitSignature(signature, signature.state == Mods::SignatureState::Trusted, output);
    } catch (const std::filesystem::filesystem_error&) {
        AddDiagnostic(diagnostics, {}, "sign", "signing key file cannot be read");
    } catch (const std::exception& error) {
        AddDiagnostic(diagnostics, {}, "sign", error.what());
    }
    return Emit(diagnostics, {}, 1, output);
}

// Only a trusted signature is valid here. Without keys, this shows who signed the package.
int Verify(const std::filesystem::path& root,
           std::span<const std::filesystem::path> keys,
           std::ostream& output) {
    std::vector<Mods::SignerPublicKey> trusted;
    for (const auto& text : keys) {
        if (!Mods::ParseKeyHex(Filesystem::GenericUtf8PathString(text), trusted.emplace_back())) {
            std::vector<Diagnostic> diagnostics;
            AddDiagnostic(diagnostics, {}, "usage", "a public key must be 64 hex digits");
            return Emit(diagnostics, {}, 2, output);
        }
    }
    const auto signature = Mods::VerifyPackage(root, trusted);
    return EmitSignature(signature, signature.state == Mods::SignatureState::Trusted, output);
}
} // namespace

int Run(std::span<const std::filesystem::path> arguments, std::ostream& output) {
    try {
        std::vector<Diagnostic> diagnostics;
        std::vector<std::string> order;
        if (arguments.size() == 3 && arguments.front() == "sign") {
            return Sign(arguments[1], arguments[2], output);
        }
        if (arguments.size() >= 2 && arguments.size() - 1 <= mods::kMaxModCount &&
            arguments.front() == "verify") {
            return Verify(arguments[1], arguments.subspan(2), output);
        }
        if (arguments.size() < 2 || arguments.size() - 1 > mods::kMaxModCount ||
            arguments.front() != "validate") {
            AddDiagnostic(diagnostics,
                          {},
                          "usage",
                          "lumpack validate <mod-dir> [<mod-dir> ...] (at most 1024 mods) | "
                          "sign <mod-dir> <key-file> | verify <mod-dir> [<public-key> ...]");
            return Emit(diagnostics, order, 2, output);
        }
        // A separate VFS per package keeps the solver's 1024-package bound
        // independent of overlay mount limits. No overlays can hide bad input.
        std::vector<mods::ModPackage> packages;
        for (const auto& root : arguments.subspan(1)) {
            mods::ModPackage package;
            if (ReadPackage(root, diagnostics, package) && CheckSignature(root, diagnostics)) {
                packages.push_back(std::move(package));
            }
        }
        if (diagnostics.empty()) {
            // Stable indices also make the solver's cycle path independent of
            // command-line order. Only order is consumed, never its identity.
            std::sort(packages.begin(), packages.end(), [](const auto& left, const auto& right) {
                return left.manifest.id < right.manifest.id;
            });
            mods::ModSolution solution;
            std::string error;
            if (!mods::ModDependencySolver::Solve(packages, solution, error)) {
                AddDiagnostic(diagnostics, {}, "dependencies", error);
            } else {
                for (const auto index : solution.order) {
                    order.push_back(packages[index].manifest.id);
                }
            }
        }
        return Emit(diagnostics, order, diagnostics.empty() ? 0 : 1, output);
    } catch (const std::exception&) {
        return 1;
    }
}

} // namespace Luminumbra::Lumpack
