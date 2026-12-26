#include "BodyKit.h"

#include "luminumbra_common/animation/BodyPalette.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/RigGeometry.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {
namespace {

namespace anim = luminumbra::animation;
namespace body = luminumbra::body;

constexpr uintmax_t kMaxManifestBytes = 4u << 20;
constexpr uintmax_t kMaxKitFileBytes = 256u << 20;

[[noreturn]] void Refuse(const std::string& rule, const std::string& message) {
    throw std::invalid_argument(rule + ": " + message);
}

std::string ReadBytes(const std::filesystem::path& path, uintmax_t limit, const char* rule) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > limit)
        Refuse(rule, path.filename().string() + " is missing or too large");
    std::ifstream in(path, std::ios::binary);
    std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (!in.good() && !in.eof())
        Refuse(rule, path.filename().string() + " cannot be read");
    return bytes;
}

struct ListedFile {
    std::string file;
    std::string sha256;
};

ListedFile Listed(const nlohmann::json& entry) {
    return {entry.at("file").get<std::string>(), entry.at("sha256").get<std::string>()};
}

} // namespace

BodyKit LoadBodyKit(const std::filesystem::path& manifestPath,
                    std::string_view expectedManifestSha256,
                    const std::filesystem::path& actionsPath,
                    std::string_view expectedActionsSha256) {
    // The reviewed pin comes first: a stale or edited manifest is refused before any file it
    // names is opened.
    const auto manifest = ReadBytes(manifestPath, kMaxManifestBytes, "kit.manifest");
    BodyKit kit;
    kit.manifestSha256 = body::Sha256Hex(manifest);
    if (kit.manifestSha256 != expectedManifestSha256)
        Refuse("kit.stale",
               "manifest " + manifestPath.filename().string() + " is " + kit.manifestSha256 +
                   ", the reviewed pin is " + std::string(expectedManifestSha256));

    body::RigGeneration generation;
    body::RigError rigError;
    if (!body::VerifyRigGeneration(manifestPath, generation, rigError))
        Refuse("kit.generation", rigError.rule + ": " + rigError.message);

    // VerifyRigGeneration accepted the manifest's strict shape, so the listing parses here.
    const auto doc = nlohmann::json::parse(manifest);
    const auto dir = manifestPath.parent_path();
    const auto mesh = Listed(doc.at("mesh"));
    const auto companion = Listed(doc.at("companion"));
    std::vector<ListedFile> clips;
    for (const auto& entry : doc.at("clips"))
        clips.push_back(Listed(entry));

    const auto stem = std::filesystem::path(mesh.file).stem().string() + ".";
    for (const auto& listed : clips) {
        const std::string_view file = listed.file;
        if (file.size() <= stem.size() + 6 || !file.starts_with(stem) || !file.ends_with(".lanim"))
            Refuse("kit.clip", "clip " + listed.file + " is not named <mesh stem>.<clip>.lanim");
        auto clip = std::make_shared<anim::AnimClipAsset>();
        if (!anim::LoadAnimClipAsset((dir / listed.file).string(), *clip))
            Refuse("kit.clip", "clip " + listed.file + " does not load");
        BodyKitClip staged{std::string(file.substr(stem.size(), file.size() - stem.size() - 6)),
                           listed.file,
                           listed.sha256,
                           std::move(clip)};
        const bool core = generation.companion.geometry &&
                          generation.companion.geometry->plan == body::RigPlan::Biped &&
                          std::find(kBipedCoreClips.begin(), kBipedCoreClips.end(), staged.name) !=
                              kBipedCoreClips.end();
        if (core)
            kit.coreClips.emplace(staged.name, std::move(staged));
        else
            kit.clips.push_back(std::move(staged));
    }
    if (generation.companion.geometry &&
        generation.companion.geometry->plan == body::RigPlan::Biped)
        for (const auto name : kBipedCoreClips)
            if (!kit.coreClips.contains(std::string(name)))
                kit.missingCoreClips.emplace_back(name);

    if (!actionsPath.empty() || !expectedActionsSha256.empty()) {
        const auto bytes = ReadBytes(actionsPath, kMaxManifestBytes, "kit.actions");
        if (body::Sha256Hex(bytes) != expectedActionsSha256) {
            Refuse("kit.actions", "action set digest mismatch");
        }
        std::vector<anim::NamedActionSource> sources;
        for (const auto& [name, core] : kit.coreClips) {
            sources.push_back({name, core.clip.get()});
        }
        for (const auto& extra : kit.clips) {
            sources.push_back({extra.name, extra.clip.get()});
        }
        try {
            kit.actions = std::make_shared<const anim::ActionSet>(anim::ReadActionSet(
                bytes, kit.manifestSha256, generation.companion,
                anim::BuildSkeleton(generation.mesh), sources));
        } catch (const std::exception& e) {
            Refuse("kit.actions", e.what());
        }
        if (ReadBytes(actionsPath, kMaxManifestBytes, "kit.actions") != bytes) {
            Refuse("kit.stale", "action set changed during staging");
        }
    }

    // Immutable readback: the manifest and every listed file must still hold the verified bytes
    // after all of them were read, so nothing changed between verification and staging.
    if (ReadBytes(manifestPath, kMaxManifestBytes, "kit.manifest") != manifest)
        Refuse("kit.stale", "manifest changed while the kit was staged");
    std::vector<ListedFile> all{mesh, companion};
    all.insert(all.end(), clips.begin(), clips.end());
    for (const auto& entry : doc.at("root_paths"))
        all.push_back(Listed(entry));
    for (const auto& listed : all)
        if (body::Sha256Hex(ReadBytes(dir / listed.file, kMaxKitFileBytes, "kit.file")) !=
            listed.sha256)
            Refuse("kit.stale", listed.file + " changed while the kit was staged");

    for (size_t tier = 0; tier < kit.palettes.size(); ++tier) {
        body::PaletteError error;
        if (!body::CompileBodyPalette(generation.mesh,
                                      generation.companion,
                                      static_cast<body::PaletteTier>(tier),
                                      kit.palettes[tier],
                                      error))
            Refuse("kit.palette", error.rule + ": " + error.message);
    }
    kit.rootPaths = std::move(generation.rootPaths);
    kit.companion = std::make_shared<const body::RigCompanion>(std::move(generation.companion));
    kit.mesh = std::make_shared<const anim::SkinnedMeshAsset>(std::move(generation.mesh));
    return kit;
}

} // namespace Luminumbra::Client::App
