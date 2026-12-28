#include "ScriptPackages.h"

#include "../core/ComponentRegistry.h"
#include "../core/StrictJson.h"
#include "../mods/ModDependencySolver.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <exception>
#include <fstream>
#include <map>
#include <string_view>
#include <system_error>
#include <utility>

namespace Luminumbra::world {
namespace {

namespace fs = std::filesystem;
namespace mods = luminumbra::mods;
using namespace strict_json;

constexpr std::string_view kSchema = "luminumbra.script_package.v1";
constexpr int kMaxDepth = 10;
constexpr std::size_t kMaxFileBytes = 256u * 1024u;
constexpr std::size_t kMaxListEntries = 256;

// Only plain relative paths, which mean the same on every platform.
bool ValidPath(std::string_view path) {
    if (path.empty() || path.size() > 256) {
        return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view part = path.substr(start, end - start);
        // This refuses "." and ".." too.
        if (part.empty() || part.front() == '.' || part.back() == '.' ||
            !std::ranges::all_of(part, [](char value) {
                return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                       (value >= '0' && value <= '9') || value == '_' || value == '.' ||
                       value == '-';
            })) {
            return false;
        }
        start = end + 1;
    }
    return true;
}

class PackageFolder {
public:
    explicit PackageFolder(const fs::path& folder)
        : m_folder(fs::canonical(folder)) {}

    [[nodiscard]] std::string Read(const std::string& path) const {
        if (!ValidPath(path)) {
            Refuse("'" + path + "' is not a plain path inside the package");
        }
        std::error_code failure;
        const fs::path file = fs::canonical(m_folder / path, failure);
        if (failure || !fs::is_regular_file(file, failure)) {
            Refuse("there is no file '" + path + "'");
        }
        // A link could lead out of the folder.
        const auto [end, unused] = std::ranges::mismatch(m_folder, file);
        if (end != m_folder.end()) {
            Refuse("'" + path + "' leads out of the package");
        }
        std::ifstream input(file, std::ios::binary);
        std::string text(kMaxFileBytes + 1, '\0');
        input.read(text.data(), static_cast<std::streamsize>(text.size()));
        if (input.bad() || !input.eof()) {
            Refuse("'" + path + "' cannot be read or is over " + std::to_string(kMaxFileBytes) +
                   " bytes");
        }
        text.resize(static_cast<std::size_t>(input.gcount()));
        return text;
    }

private:
    fs::path m_folder;
};

const Json& List(const Json& object, const char* key) {
    const Json& list = object.at(key);
    if (!list.is_array() || list.size() > kMaxListEntries) {
        Refuse("'" + std::string(key) + "' must be a list of at most " +
               std::to_string(kMaxListEntries) + " entries");
    }
    return list;
}

std::vector<std::string> TextList(const Json& object, const char* key) {
    std::vector<std::string> texts;
    if (object.contains(key)) {
        for (const Json& entry : List(object, key)) {
            if (!entry.is_string()) {
                Refuse("'" + std::string(key) + "' must hold strings");
            }
            texts.push_back(entry.get<std::string>());
        }
    }
    return texts;
}

ScriptTask ParseTask(const Json& json) {
    RequireKeys(json, {"phase", "function"}, {"after", "before"});
    return {Text(json, "phase"),
            Text(json, "function"),
            TextList(json, "after"),
            TextList(json, "before")};
}

ScriptCommand ParseCommand(const Json& json) {
    RequireKeys(json, {"name", "description", "function"}, {"arguments"});
    ScriptCommand command{Text(json, "name"), Text(json, "description"), Text(json, "function")};
    if (json.contains("arguments")) {
        for (const Json& argument : List(json, "arguments")) {
            RequireKeys(argument, {"name", "min", "max"});
            constexpr std::int64_t limit = ComponentDeclaration::kMaxValue;
            command.arguments.push_back({Text(argument, "name"),
                                         Number(argument, "min", -limit, limit),
                                         Number(argument, "max", -limit, limit)});
        }
    }
    return command;
}

PackageScript ParseScript(const PackageFolder& folder, const Json& json) {
    RequireKeys(json, {"id", "source"}, {"task", "commands"});
    std::string id = Text(json, "id");
    const std::string path = Text(json, "source");
    const std::string source = folder.Read(path);
    std::string error;
    auto program = scripting::BoundedScriptProgram::Compile(id, source, error);
    if (!program) {
        Refuse("'" + path + "': " + error);
    }
    PackageScript script{std::move(id), std::move(*program)};
    if (json.contains("task")) {
        script.task = ParseTask(json.at("task"));
    }
    if (json.contains("commands")) {
        for (const Json& command : List(json, "commands")) {
            script.commands.push_back(ParseCommand(command));
        }
    }
    return script;
}

scripting::BoundedScriptLimits ParseLimits(const Json& json) {
    RequireKeys(json, {}, {"steps", "allocation_bytes"});
    scripting::BoundedScriptLimits limits;
    // ScriptModule::Create checks the range.
    if (json.contains("steps")) {
        limits.steps =
            static_cast<std::uint64_t>(Number(json, "steps", 1, ComponentDeclaration::kMaxValue));
    }
    if (json.contains("allocation_bytes")) {
        limits.allocation_bytes = static_cast<std::uint64_t>(
            Number(json, "allocation_bytes", 1, ComponentDeclaration::kMaxValue));
    }
    return limits;
}

ScriptPackage ParsePackage(const PackageFolder& folder) {
    const Json json = ParseStrict(folder.Read("scripts.json"), kMaxDepth);
    RequireKeys(json, {"schema", "components", "scripts"}, {"limits"});
    if (Text(json, "schema") != kSchema) {
        Refuse("'schema' must be \"" + std::string(kSchema) + "\"");
    }
    ScriptPackage package;
    for (const std::string& path : TextList(json, "components")) {
        std::string error;
        auto component = ComponentDeclaration::Parse(folder.Read(path), error);
        if (!component) {
            Refuse("'" + path + "': " + error);
        }
        package.components.push_back(std::move(*component));
    }
    for (const Json& script : List(json, "scripts")) {
        package.scripts.push_back(ParseScript(folder, script));
    }
    if (json.contains("limits")) {
        package.limits = ParseLimits(json.at("limits"));
    }
    return package;
}

std::array<std::uint8_t, 32> HashBytes(std::string_view hex) {
    std::array<std::uint8_t, 32> bytes{};
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        const char* digits = hex.data() + index * 2;
        std::from_chars(digits, digits + 2, bytes[index], 16);
    }
    return bytes;
}

// Empty if a save can always hold the components of the host and of all packages together.
std::string SavedSizeRefusal(std::span<const std::unique_ptr<ScriptModule>> modules,
                             std::size_t host_bytes) {
    std::size_t total = host_bytes;
    const ScriptModule* over = nullptr;
    for (const auto& module : modules) {
        total += module->max_saved_bytes();
        if (over == nullptr && total > ComponentRegistry::kMaxBytes) {
            over = module.get();
        }
    }
    if (over == nullptr) {
        return {};
    }
    std::string text = "package '" + over->id() + "' goes over the save limit: the components of ";
    text += host_bytes == 0 ? "all packages" : "all packages and the host";
    text += " can need " + std::to_string(total) + " bytes, and a save holds at most " +
            std::to_string(ComponentRegistry::kMaxBytes) + ". ";
    if (host_bytes != 0) {
        text += "The host's own components need " + std::to_string(host_bytes) + " of them. ";
    }
    return text + "Lower max_entities or remove a package.";
}

std::string RegistrationRefusal(SessionModuleResult result) {
    using Result = SessionModuleResult;
    switch (result) {
        case Result::Busy:
            return "cannot load while the session is busy";
        case Result::DuplicateModule:
            return "has the id of a module that is already loaded";
        case Result::InvalidTask:
        case Result::DuplicateTask:
            return "has a task that is not valid or already exists";
        case Result::UnknownPhase:
            return "has a task in a phase that does not exist";
        case Result::MissingDependency:
        case Result::LaterPhaseDependency:
        case Result::Cycle:
            return "has a task with an 'after' or 'before' that cannot be met";
        case Result::InvalidCommand:
            return "has a command that is not valid or already exists";
        case Result::InvalidComponent:
        case Result::DuplicateComponent:
            return "has a component that is not valid or already exists";
        case Result::LimitExceeded:
            return "goes over a limit of the session";
        default:
            return "cannot be registered (result " + std::to_string(static_cast<int>(result)) + ")";
    }
}

// In load order. Returns the reason for a refusal.
std::string CheckTogether(std::span<const std::unique_ptr<ScriptModule>> modules) {
    std::map<std::string, std::string, std::less<>> owners;
    for (const auto& module : modules) {
        for (const std::string& component : module->component_ids()) {
            const auto [owner, added] = owners.emplace(component, module->id());
            if (!added) {
                return "package '" + module->id() + "' declares component '" + component +
                       "', which package '" + owner->second + "' already declares";
            }
        }
    }
    return SavedSizeRefusal(modules, 0);
}

} // namespace

std::optional<ScriptPackageSource> ReadScriptPackage(const fs::path& folder, std::string& error) {
    const auto name = folder.filename().generic_u8string();
    const std::string prefix = "package folder '" + std::string(name.begin(), name.end()) + "': ";
    try {
        const PackageFolder files(folder);
        ScriptPackageSource source;
        std::string reason;
        if (!mods::ModManifest::Parse(files.Read("mod.json"), source.manifest, reason)) {
            Refuse("'mod.json': " + reason);
        }
        source.package = ParsePackage(files);
        error.clear();
        return source;
    } catch (const std::exception& refusal) {
        error = prefix + refusal.what();
        return std::nullopt;
    }
}

std::optional<ScriptPackages> ScriptPackages::Admit(std::vector<ScriptPackageSource> sources,
                                                    std::string& error) {
    if (sources.size() > mods::PackageIdentity::kMaxCount) {
        error =
            "there are more than " + std::to_string(mods::PackageIdentity::kMaxCount) + " packages";
        return std::nullopt;
    }
    std::vector<mods::ModPackage> packages;
    std::vector<std::unique_ptr<ScriptModule>> modules;
    for (ScriptPackageSource& source : sources) {
        // The tier says what a package may hold: code needs sim_script, and a package with
        // only components and data is sim_data. Every other check below is the same for both.
        const mods::ModTier tier = source.manifest.tier;
        if (tier != mods::ModTier::SimScript && tier != mods::ModTier::SimData) {
            error =
                "package '" + source.manifest.id + "' must have the tier sim_script or sim_data";
            return std::nullopt;
        }
        const bool has_scripts = !source.package.scripts.empty();
        if (tier == mods::ModTier::SimData && has_scripts) {
            error = "package '" + source.manifest.id +
                    "' has the tier sim_data and cannot hold scripts";
            return std::nullopt;
        }
        if (tier == mods::ModTier::SimScript && !has_scripts) {
            error = "package '" + source.manifest.id +
                    "' has the tier sim_script and must hold at least one script";
            return std::nullopt;
        }
        source.package.id = source.manifest.id;
        source.package.version = source.manifest.version;
        auto module = ScriptModule::Create(std::move(source.package), error);
        if (!module) {
            return std::nullopt;
        }
        packages.push_back({std::move(source.manifest), HashBytes(module->content_hash())});
        modules.push_back(std::move(module));
    }
    mods::ModSolution solution;
    if (!mods::ModDependencySolver::Solve(packages, solution, error)) {
        return std::nullopt;
    }
    // A data package must work without code, so it cannot need a package that runs scripts.
    for (const mods::ModPackage& package : packages) {
        if (package.manifest.tier != mods::ModTier::SimData) {
            continue;
        }
        for (const mods::ModDependency& dependency : package.manifest.dependencies) {
            for (const mods::ModPackage& other : packages) {
                if (other.manifest.id == dependency.id &&
                    other.manifest.tier == mods::ModTier::SimScript) {
                    error = "package '" + package.manifest.id +
                            "' has the tier sim_data and cannot depend on package '" +
                            dependency.id + "', which holds scripts";
                    return std::nullopt;
                }
            }
        }
    }
    ScriptPackages result;
    for (const std::size_t index : solution.order) {
        result.m_modules.push_back(std::move(modules[index]));
    }
    error = CheckTogether(result.m_modules);
    if (!error.empty()) {
        return std::nullopt;
    }
    return result;
}

std::optional<ScriptPackages> ScriptPackages::Load(const fs::path& root, std::string& error) {
    std::vector<fs::path> folders;
    if (!root.empty()) {
        try {
            for (const fs::directory_entry& entry : fs::directory_iterator(root)) {
                if (entry.is_directory() &&
                    !entry.path().filename().generic_u8string().starts_with(u8'.')) {
                    folders.push_back(entry.path());
                }
            }
        } catch (const fs::filesystem_error& failure) {
            error = "the package folder cannot be read: " + failure.code().message();
            return std::nullopt;
        }
    }
    // The first refusal must not depend on the file system's order.
    std::ranges::sort(folders);
    std::vector<ScriptPackageSource> sources;
    for (const fs::path& folder : folders) {
        auto source = ReadScriptPackage(folder, error);
        if (!source) {
            return std::nullopt;
        }
        sources.push_back(std::move(*source));
    }
    return Admit(std::move(sources), error);
}

std::vector<mods::PackageIdentity> ScriptPackages::identities() const {
    std::vector<mods::PackageIdentity> identities;
    for (const auto& module : m_modules) {
        identities.push_back({module->id(), module->content_digest()});
    }
    return identities;
}

std::size_t ScriptPackages::max_saved_bytes() const noexcept {
    std::size_t bytes = 0;
    for (const auto& module : m_modules) {
        bytes += module->max_saved_bytes();
    }
    return bytes;
}

bool RegisterScriptPackages(SessionModuleHost& session,
                            const ScriptPackages& packages,
                            std::string& error) {
    error.clear();
    const auto modules = packages.modules();
    if (modules.empty()) {
        return true;
    }
    const ComponentRegistry& host = session.RegisteredComponents();
    if (const ComponentCodec* unsized = host.FirstUnsized()) {
        error = "package '" + modules.front()->id() + "' cannot load: the host's component '" +
                unsized->id +
                "' does not state max_record_bytes, so nothing can check the save limit";
        return false;
    }
    error = SavedSizeRefusal(modules, host.max_saved_bytes());
    if (!error.empty()) {
        return false;
    }
    for (std::size_t index = 0; index < modules.size(); ++index) {
        ScriptModule& module = *modules[index];
        const auto result = session.RegisterModule(module.id(), module.Module());
        if (result == SessionModuleResult::Ok) {
            continue;
        }
        error = "package '" + module.id() + "' " + RegistrationRefusal(result);
        while (index-- > 0) {
            (void)session.UnregisterModule(modules[index]->id());
        }
        return false;
    }
    return true;
}

bool LoadScriptPackages(SessionModuleHost& session,
                        const fs::path& root,
                        ScriptPackages& packages,
                        std::string& error) {
    auto loaded = ScriptPackages::Load(root, error);
    if (!loaded || !RegisterScriptPackages(session, *loaded, error)) {
        error = "Script packages refused: " + error;
        return false;
    }
    packages = std::move(*loaded);
    return true;
}

} // namespace Luminumbra::world
