#include "Lumpack.h"

#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/mods/ModArchive.h"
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

// The archive counterpart of the folder checks below.
bool ReadArchive(const Mods::ModArchive& archive,
                 const std::string& path,
                 std::vector<Diagnostic>& diagnostics,
                 mods::ModPackage& package) {
    const auto files = archive.files();
    if (std::find(files.paths.begin(), files.paths.end(), "mod.json") == files.paths.end()) {
        AddDiagnostic(diagnostics, path, "manifest_missing", "mod.json is required");
        return false;
    }
    std::vector<std::uint8_t> bytes;
    try {
        bytes = files.read("mod.json", mods::kMaxManifestBytes);
    } catch (const std::exception&) {
        AddDiagnostic(diagnostics, path, "manifest_size", "mod.json exceeds 65536 bytes");
        return false;
    }
    std::string error;
    if (!mods::ModManifest::Parse(
            std::string(bytes.begin(), bytes.end()), package.manifest, error)) {
        AddDiagnostic(diagnostics, path, "manifest", error);
        return false;
    }
    // The reader already refused every other alias of "sim", such as a trailing dot.
    const auto is_simulation = [](const std::string& file) {
        return (file.size() == 3 || (file.size() > 3 && file[3] == '/')) && (file[0] | 32) == 's' &&
               (file[1] | 32) == 'i' && (file[2] | 32) == 'm';
    };
    if (package.manifest.tier == mods::ModTier::ClientCosmetic &&
        std::any_of(files.paths.begin(), files.paths.end(), is_simulation)) {
        AddDiagnostic(
            diagnostics, path, "content", "cosmetic content cannot provide simulation paths");
        return false;
    }
    return true;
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
        if (Mods::IsArchivePath(root)) {
            try {
                return ReadArchive(Mods::ModArchive::Open(root), path, diagnostics, package);
            } catch (const std::exception& error) {
                AddDiagnostic(diagnostics, path, stage, error.what());
                return false;
            }
        }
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

// Readers see the old file or the complete new one.
void WriteComplete(const std::filesystem::path& target, std::span<const std::uint8_t> bytes) {
    auto temporary = target;
    temporary += ".tmp";
    std::error_code error;
    try {
        Mods::WriteNewFile(temporary, bytes);
        std::filesystem::rename(temporary, target);
    } catch (const std::exception&) {
        std::filesystem::remove(temporary, error);
        throw std::runtime_error("output file cannot be written");
    }
}

std::vector<std::uint8_t> ToBytes(std::string_view text) {
    return {text.begin(), text.end()};
}

// Signs the bytes that were checked, then replaces the archive.
void SignArchive(const std::filesystem::path& path, const Mods::SigningKey& key) {
    const auto archive = Mods::ModArchive::Open(path);
    auto files = archive.files();
    const std::string name(Mods::kSignatureFileName);
    const auto place =
        std::lower_bound(files.paths.begin(), files.paths.end(), name, Vfs::Utf8ByteLess{});
    if (place == files.paths.end() || *place != name) {
        files.paths.insert(place, name);
    }
    files.read = [read = files.read, name, document = ToBytes(Mods::SignPackage(files, key))](
                     const std::string& file, std::uint64_t limit) {
        return file == name ? document : read(file, limit);
    };
    WriteComplete(path, Mods::ModArchive::Pack(files).bytes());
}

void SignFolder(const std::filesystem::path& root, const Mods::SigningKey& key) {
    WriteComplete(root / Filesystem::PathFromUtf8(Mods::kSignatureFileName),
                  ToBytes(Mods::SignPackage(root, key)));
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
        try {
            Mods::IsArchivePath(root) ? SignArchive(root, key) : SignFolder(root, key);
        } catch (...) {
            Mods::WipeKey(key);
            throw;
        }
        Mods::WipeKey(key);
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

bool ParseKeys(std::span<const std::filesystem::path> keys,
               std::vector<Mods::SignerPublicKey>& trusted,
               std::vector<Diagnostic>& diagnostics) {
    for (const auto& text : keys) {
        if (!Mods::ParseKeyHex(Filesystem::GenericUtf8PathString(text), trusted.emplace_back())) {
            AddDiagnostic(diagnostics, {}, "usage", "a public key must be 64 hex digits");
            return false;
        }
    }
    return true;
}

// Only a trusted signature is valid here. Without keys, this shows who signed the package.
int Verify(const std::filesystem::path& root,
           std::span<const std::filesystem::path> keys,
           std::ostream& output) {
    std::vector<Mods::SignerPublicKey> trusted;
    std::vector<Diagnostic> diagnostics;
    if (!ParseKeys(keys, trusted, diagnostics)) {
        return Emit(diagnostics, {}, 2, output);
    }
    const auto signature = Mods::VerifyPackage(root, trusted);
    return EmitSignature(signature, signature.state == Mods::SignatureState::Trusted, output);
}

int Pack(const std::filesystem::path& root,
         const std::filesystem::path& target,
         std::ostream& output) {
    std::vector<Diagnostic> diagnostics;
    mods::ModPackage package;
    if (!ReadPackage(root, diagnostics, package)) {
        return Emit(diagnostics, {}, 1, output);
    }
    try {
        if (std::filesystem::exists(std::filesystem::symlink_status(target))) {
            throw std::invalid_argument("the output file already exists");
        }
        const auto absolute = Filesystem::AbsolutePath(target);
        if (IsInside(absolute.parent_path(), root) ||
            std::filesystem::equivalent(absolute.parent_path(), root)) {
            throw std::invalid_argument("the output file must be outside the package");
        }
        const auto archive = Mods::ModArchive::Pack(Mods::OpenPackageFolder(root));
        // Check the result, not the folder: a file could change while it is packed.
        const auto signature = Mods::VerifyPackage(archive.files(), {});
        if (signature.state == Mods::SignatureState::Invalid) {
            throw std::runtime_error("package changed after it was signed");
        }
        WriteComplete(target, archive.bytes());
        return EmitSignature(signature, true, output);
    } catch (const std::filesystem::filesystem_error&) {
        AddDiagnostic(diagnostics, {}, "pack", "package or output path cannot be used");
    } catch (const std::exception& error) {
        AddDiagnostic(diagnostics, {}, "pack", error.what());
    }
    return Emit(diagnostics, {}, 1, output);
}

int Unpack(const std::filesystem::path& source,
           const std::filesystem::path& target,
           std::span<const std::filesystem::path> keys,
           std::ostream& output) {
    std::vector<Mods::SignerPublicKey> trusted;
    std::vector<Diagnostic> diagnostics;
    if (!ParseKeys(keys, trusted, diagnostics)) {
        return Emit(diagnostics, {}, 2, output);
    }
    try {
        // One owned archive: what is checked here is what is written.
        const auto archive = Mods::ModArchive::Open(source);
        mods::ModPackage package;
        if (!ReadArchive(
                archive, Filesystem::GenericUtf8PathString(source), diagnostics, package)) {
            return Emit(diagnostics, {}, 1, output);
        }
        const auto signature = Mods::VerifyPackage(archive.files(), trusted);
        if (signature.state == Mods::SignatureState::Invalid ||
            (!trusted.empty() && signature.state != Mods::SignatureState::Trusted)) {
            return EmitSignature(signature, false, output);
        }
        archive.Unpack(target);
        return EmitSignature(signature, true, output);
    } catch (const std::filesystem::filesystem_error&) {
        AddDiagnostic(diagnostics, {}, "unpack", "archive or destination path cannot be used");
    } catch (const std::exception& error) {
        AddDiagnostic(diagnostics, {}, "unpack", error.what());
    }
    return Emit(diagnostics, {}, 1, output);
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
        if (arguments.size() == 3 && arguments.front() == "pack") {
            return Pack(arguments[1], arguments[2], output);
        }
        if (arguments.size() >= 3 && arguments.size() - 1 <= mods::kMaxModCount &&
            arguments.front() == "unpack") {
            return Unpack(arguments[1], arguments[2], arguments.subspan(3), output);
        }
        if (arguments.size() < 2 || arguments.size() - 1 > mods::kMaxModCount ||
            arguments.front() != "validate") {
            AddDiagnostic(diagnostics,
                          {},
                          "usage",
                          "lumpack validate <mod> [<mod> ...] (at most 1024 mods) | "
                          "sign <mod> <key-file> | verify <mod> [<public-key> ...] | "
                          "pack <mod-dir> <new-file> | "
                          "unpack <file> <new-dir> [<public-key> ...]");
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
