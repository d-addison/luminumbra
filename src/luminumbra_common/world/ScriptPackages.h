#pragma once

#include "../mods/ModManifest.h"
#include "../mods/PackageIdentity.h"
#include "ScriptModule.h"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::world {

// One package before admission. Admission takes the id and version from the manifest.
struct ScriptPackageSource {
    luminumbra::mods::ModManifest manifest;
    ScriptPackage package;
};

// Reads a package folder: `mod.json`, `scripts.json` and the files that `scripts.json` names.
// On refusal it returns nothing, and `error` names the folder and the file.
[[nodiscard]] std::optional<ScriptPackageSource>
ReadScriptPackage(const std::filesystem::path& folder, std::string& error);

// The script packages of one session, in load order. They must outlive the session that they
// are registered with.
class ScriptPackages {
public:
    // Checks the packages against each other. All of them are admitted, or none. On refusal,
    // `error` names the package.
    //
    // The tier is sim_script for a package with scripts and sim_data for one without. A
    // sim_data package cannot depend on a sim_script package. Both get the same checks.
    //
    // A save holds at most ComponentRegistry::kMaxBytes for all components together. Admission
    // refuses packages that could go over that limit, so that play cannot reach a state that
    // does not save. RegisterScriptPackages checks again with the host's own components.
    [[nodiscard]] static std::optional<ScriptPackages>
    Admit(std::vector<ScriptPackageSource> sources, std::string& error);

    // Reads and admits every folder directly inside `root`, except names that start with '.'.
    // An empty `root` means no packages.
    [[nodiscard]] static std::optional<ScriptPackages> Load(const std::filesystem::path& root,
                                                            std::string& error);

    [[nodiscard]] std::span<const std::unique_ptr<ScriptModule>> modules() const noexcept {
        return m_modules;
    }
    // The same as GameSession::PackageIdentities once these packages are registered.
    [[nodiscard]] std::vector<luminumbra::mods::PackageIdentity> identities() const;
    // The most that a save can need for the components of all packages.
    [[nodiscard]] std::size_t max_saved_bytes() const noexcept;

private:
    std::vector<std::unique_ptr<ScriptModule>> m_modules;
};

// Registers all packages in load order, or none. `error` names the package that was refused.
[[nodiscard]] bool RegisterScriptPackages(SessionModuleHost& session,
                                          const ScriptPackages& packages,
                                          std::string& error);

// What every host does with its `--packages` folder: loads it and registers the packages.
// `packages` must hold none that are registered, and must outlive the session.
[[nodiscard]] bool LoadScriptPackages(SessionModuleHost& session,
                                      const std::filesystem::path& root,
                                      ScriptPackages& packages,
                                      std::string& error);

} // namespace Luminumbra::world
