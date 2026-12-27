#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/ScriptPackages.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using Luminumbra::ComponentCodec;
using Luminumbra::ComponentDeclaration;
using Luminumbra::ComponentRecord;
using Luminumbra::ComponentRegistry;
using Luminumbra::world::GameSession;
using Luminumbra::world::LoadScriptPackages;
using Luminumbra::world::RegisterScriptPackages;
using Luminumbra::world::ScriptPackages;
using Luminumbra::world::ScriptPackageSource;
using Luminumbra::world::SessionModule;
using Luminumbra::world::SessionModuleResult;
namespace fs = std::filesystem;

const char* const kFixtures = LUMINUMBRA_SOURCE_ROOT "/test/fixtures/script_packages";

std::string ReadText(const fs::path& file) {
    std::ifstream input(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

void WriteText(const fs::path& file, std::string_view text) {
    std::ofstream(file, std::ios::binary) << text;
}

void Replace(const fs::path& file, std::string_view from, std::string_view to) {
    std::string text = ReadText(file);
    const auto at = text.find(from);
    ASSERT_NE(at, std::string::npos) << file << " has no " << from;
    WriteText(file, text.replace(at, from.size(), to));
}

// Throws the refusal, which fails the test.
ScriptPackages Need(std::optional<ScriptPackages> packages, const std::string& error) {
    if (!packages) {
        throw std::runtime_error(error);
    }
    return std::move(*packages);
}

ScriptPackages Load(const fs::path& root) {
    std::string error;
    auto packages = ScriptPackages::Load(root, error);
    return Need(std::move(packages), error);
}

// A copy of the fixture packages that a test can change.
class ScriptPackagesTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        m_folder = fs::temp_directory_path() / ("lum-script-packages-" + std::to_string(stamp));
        fs::create_directories(m_folder);
        m_root = m_folder / "packages";
        Reset();
    }
    void TearDown() override {
        std::error_code ignored;
        fs::remove_all(m_folder, ignored);
    }
    void Reset() {
        fs::remove_all(m_root);
        fs::copy(kFixtures, m_root, fs::copy_options::recursive);
    }
    [[nodiscard]] fs::path Embers(const char* file) const {
        return m_root / "a_embers" / file;
    }
    // Adds a folder with a package that holds one component and, if asked, scripts. The
    // folder name sorts as given, and "dependencies" is the text inside the manifest list.
    void AddPackage(const std::string& folder,
                    const std::string& id,
                    const std::string& tier,
                    const std::string& dependencies = "") const {
        const fs::path root = m_root / folder;
        fs::create_directories(root / "components");
        WriteText(root / "mod.json",
                  R"({"schema": "luminumbra.mod.manifest.v1", "id": ")" + id +
                      R"(", "version": "1.0.0", "tier": ")" + tier + R"(", "dependencies": [)" +
                      dependencies + "]}");
        WriteText(root / "components/data.json",
                  R"({"schema": "luminumbra.component.v1", "id": ")" + id +
                      R"(", "version": 1, "required": true, "max_entities": 8, "fields": [)"
                      R"({"name": "level", "type": "integer", "min": 0, "max": 100, )"
                      R"("default": 5}]})");
        WriteText(root / "scripts.json",
                  R"({"schema": "luminumbra.script_package.v1", )"
                  R"("components": ["components/data.json"], "scripts": []})");
    }
    [[nodiscard]] fs::path Package(const char* folder, const char* file) const {
        return m_root / folder / file;
    }
    [[nodiscard]] std::string Refusal() const {
        std::string error;
        EXPECT_FALSE(ScriptPackages::Load(m_root, error).has_value());
        return error;
    }
    // The hash of test.embers.
    [[nodiscard]] std::string Hash() const {
        return Load(m_root).modules().back()->content_hash();
    }
    void ExpectRefusal(std::string_view package, std::string_view reason) const {
        const std::string error = Refusal();
        EXPECT_NE(error.find(package), std::string::npos) << error;
        EXPECT_NE(error.find(reason), std::string::npos) << error;
    }

    fs::path m_folder;
    fs::path m_root;
};

// A module of the host with one component written in C++. Zero bytes means no stated size.
SessionModule HostModule(std::size_t max_record_bytes) {
    ComponentCodec codec;
    codec.id = "host.store";
    codec.version = 1;
    codec.encode = [](const void*, const entt::registry&, std::vector<ComponentRecord>&) {
        return true;
    };
    codec.validate = [](std::span<const ComponentRecord>, std::string&) {
        return true;
    };
    codec.decode = [](void*, entt::registry&, std::span<const ComponentRecord>) noexcept {
    };
    codec.max_record_bytes = max_record_bytes;
    SessionModule module;
    module.components.push_back(codec);
    return module;
}

// Each of its entities takes 64 values.
ScriptPackageSource LargePackage(const std::string& id, std::size_t entities) {
    std::string json = R"({"schema": "luminumbra.component.v1", "id": ")" + id +
                       R"(.store", "version": 1, "required": true, "max_entities": )" +
                       std::to_string(entities) + R"(, "fields": [)";
    for (int field = 0; field < 64; ++field) {
        json += (field == 0 ? "" : ", ");
        json += R"({"name": "f)" + std::to_string(field) +
                R"(", "type": "integer", "min": 0, "max": 9007199254740991, "default": 0})";
    }
    json += "]}";
    std::string error;
    auto component = ComponentDeclaration::Parse(json, error);
    EXPECT_TRUE(component.has_value()) << error;
    ScriptPackageSource source;
    source.manifest.id = id;
    source.manifest.version = "1.0.0";
    source.manifest.tier = luminumbra::mods::ModTier::SimData;
    if (component) {
        source.package.components.push_back(std::move(*component));
    }
    return source;
}

TEST_F(ScriptPackagesTest, FixturesLoadInDependencyOrderAndRunInASession) {
    const auto packages = Load(kFixtures);
    ASSERT_EQ(packages.modules().size(), 2u);
    // test.embers depends on test.breeze, although its folder comes first.
    auto& breeze = *packages.modules()[0];
    auto& embers = *packages.modules()[1];
    EXPECT_EQ(breeze.id(), "test.breeze");
    EXPECT_EQ(embers.id(), "test.embers");
    EXPECT_EQ(embers.component_ids(),
              (std::vector<std::string>{"test.ember", "test.embers.script-failures"}));

    std::string error;
    GameSession session;
    ASSERT_TRUE(RegisterScriptPackages(session, packages, error)) << error;
    EXPECT_EQ(session.PackageIdentities(), packages.identities());
    ASSERT_TRUE(embers.Component("test.ember")->Add(1));
    ASSERT_TRUE(breeze.Component("test.breeze")->Add(2));
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
    EXPECT_EQ(embers.Component("test.ember")->rows().at(1)[0], 99);
    EXPECT_EQ(breeze.Component("test.breeze")->rows().at(2)[0], 1);
}

TEST_F(ScriptPackagesTest, NoFolderMeansNoPackagesButAMissingFolderIsRefused) {
    EXPECT_TRUE(Load({}).modules().empty());
    GameSession session;
    EXPECT_TRUE(session.PackageIdentities().empty());

    fs::remove_all(m_root);
    EXPECT_NE(Refusal().find("cannot be read"), std::string::npos);
}

TEST_F(ScriptPackagesTest, RegistrationIsAllOrNothingAndNamesThePackage) {
    Replace(Embers("scripts.json"), "test.breeze.blow", "test.breeze.none");
    std::string error;
    const auto packages = Load(m_root);
    GameSession session;
    EXPECT_FALSE(RegisterScriptPackages(session, packages, error));
    EXPECT_NE(error.find("'test.embers'"), std::string::npos) << error;
    EXPECT_TRUE(session.PackageIdentities().empty());
}

TEST_F(ScriptPackagesTest, HostsLoadAFolderInOneStep) {
    std::string error;
    ScriptPackages packages;
    GameSession session;
    ASSERT_TRUE(LoadScriptPackages(session, kFixtures, packages, error)) << error;
    EXPECT_EQ(session.PackageIdentities(), Load(kFixtures).identities());
    EXPECT_EQ(packages.modules().size(), 2u);

    Replace(Embers("scripts.json"), "test.breeze.blow", "test.breeze.none");
    ScriptPackages none;
    GameSession refused;
    EXPECT_FALSE(LoadScriptPackages(refused, m_root, none, error));
    EXPECT_NE(error.find("Script packages refused: package 'test.embers'"), std::string::npos)
        << error;
    EXPECT_TRUE(none.modules().empty());
    EXPECT_TRUE(refused.PackageIdentities().empty());
}

TEST_F(ScriptPackagesTest, TheHashCoversMeaningAndNotLayout) {
    const std::string original = Hash();
    ASSERT_EQ(original.size(), 64u);

    Replace(Embers("scripts.json"), "{\n", "{\n\n    ");
    Replace(Embers("components/ember.json"), "{\n", "{ ");
    EXPECT_EQ(Hash(), original);

    const std::pair<const char*, std::pair<const char*, const char*>> changes[] = {
        {"scripts/cool.luau", {"heat - 1", "heat - 2"}},
        {"components/ember.json", {"\"default\": 100", "\"default\": 101"}},
        {"components/ember.json", {"\"max_entities\": 64", "\"max_entities\": 65"}},
        {"components/ember.json", {"\"required\": true", "\"required\": false"}},
        {"scripts.json", {"\"steps\": 50000", "\"steps\": 50001"}},
        {"scripts.json", {"\"max\": 1000}", "\"max\": 1001}"}},
        {"scripts.json", {"\"after\": [\"test.breeze.blow\"]", "\"after\": []"}},
        {"mod.json",
         {"\"version\": \"1.0.0\",\n  \"tier\"", "\"version\": \"1.0.1\",\n  \"tier\""}},
    };
    for (const auto& [file, change] : changes) {
        Reset();
        Replace(Embers(file), change.first, change.second);
        EXPECT_NE(Hash(), original) << file << ": " << change.second;
    }
}

TEST_F(ScriptPackagesTest, BadFilesAreRefusedByName) {
    struct Case {
        const char* file;
        const char* from;
        const char* to;
        const char* reason;
    };
    const Case cases[] = {
        {"scripts.json", "scripts/cool.luau", "../b_breeze/scripts/blow.luau", "not a plain path"},
        {"scripts.json", "scripts/cool.luau", "/etc/hostname", "not a plain path"},
        {"scripts.json", "scripts/cool.luau", "scripts\\\\cool.luau", "not a plain path"},
        {"scripts.json", "scripts/cool.luau", "scripts/none.luau", "no file 'scripts/none.luau'"},
        {"scripts.json", "script_package.v1", "script_package.v2", "'schema' must be"},
        {"scripts.json", "\"components\"", "\"extra\": 1, \"components\"", "extra"},
        {"scripts.json", "\"components\"", "\"scripts\": [], \"components\"", "repeated key"},
        {"scripts/cool.luau", "local M = {}", "local M = {", "scripts/cool.luau"},
        {"components/ember.json", "\"max_entities\": 64", "\"max_entities\": 0", "max_entities"},
        {"mod.json", "\"tier\"", "\"tiers\"", "mod.json"},
        {"mod.json", "sim_script", "sim_data", "cannot hold scripts"},
        {"mod.json", "sim_script", "sim_native", "sim_script or sim_data"},
        {"mod.json", "^1.0.0", "^2.0.0", "test.breeze"},
    };
    for (const Case& test : cases) {
        Reset();
        Replace(Embers(test.file), test.from, test.to);
        SCOPED_TRACE(test.to);
        ExpectRefusal("embers", test.reason);
    }

    Reset();
    WriteText(Embers("scripts/cool.luau"), std::string(256u * 1024u + 1, ' '));
    ExpectRefusal("a_embers", "is over 262144 bytes");

    Reset();
    fs::remove(Embers("mod.json"));
    ExpectRefusal("a_embers", "no file 'mod.json'");
}

TEST_F(ScriptPackagesTest, ADataPackageIsAdmittedAndLoadsAfterWhatItNeeds) {
    AddPackage("c_data", "test.data", "sim_data");
    AddPackage(
        "a_first", "test.data.first", "sim_data", R"({"id": "test.data", "version": "^1.0.0"})");
    const auto packages = Load(m_root);
    ASSERT_EQ(packages.modules().size(), 4u);
    std::vector<std::string> order;
    for (const auto& module : packages.modules()) {
        order.push_back(module->id());
    }
    const auto at = [&](const char* id) {
        return std::find(order.begin(), order.end(), id) - order.begin();
    };
    EXPECT_LT(at("test.data"), at("test.data.first"));
    EXPECT_LT(at("test.breeze"), at("test.embers"));

    // It only adds its component: no script task, so no failure counter either.
    for (const auto& module : packages.modules()) {
        if (module->id() == "test.data") {
            EXPECT_EQ(module->component_ids(), (std::vector<std::string>{"test.data"}));
        }
    }
    std::string error;
    GameSession session;
    ASSERT_TRUE(RegisterScriptPackages(session, packages, error)) << error;
    EXPECT_EQ(session.PackageIdentities(), packages.identities());
    EXPECT_EQ(session.PackageIdentities().size(), 4u);
    for (const auto& module : packages.modules()) {
        if (module->id() == "test.data") {
            ASSERT_TRUE(module->Component("test.data")->Add(3));
            EXPECT_EQ(module->Component("test.data")->rows().at(3)[0], 5);
        }
    }
    ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
}

TEST_F(ScriptPackagesTest, ADataPackageHashCoversItsMeaning) {
    AddPackage("c_data", "test.data", "sim_data");
    const auto hash = [&] {
        const auto packages = Load(m_root);
        for (const auto& module : packages.modules()) {
            if (module->id() == "test.data") {
                return module->content_hash();
            }
        }
        return std::string();
    };
    const std::string original = hash();
    ASSERT_EQ(original.size(), 64u);
    Replace(Package("c_data", "components/data.json"), "{\"schema\"", "{ \"schema\"");
    EXPECT_EQ(hash(), original);
    Replace(Package("c_data", "components/data.json"), "\"default\": 5", "\"default\": 6");
    EXPECT_NE(hash(), original);
}

TEST_F(ScriptPackagesTest, ATierIsRefusedThatDoesNotFitWhatThePackageHolds) {
    // Scripts need sim_script, and sim_script needs at least one script.
    AddPackage("c_data", "test.data", "sim_data");
    WriteText(Package("c_data", "scripts.json"), ReadText(Package("b_breeze", "scripts.json")));
    fs::copy(m_root / "b_breeze/scripts", m_root / "c_data/scripts", fs::copy_options::recursive);
    Replace(Package("c_data", "scripts.json"), "components/breeze.json", "components/data.json");
    ExpectRefusal("test.data", "cannot hold scripts");

    Reset();
    AddPackage("c_data", "test.data", "sim_script");
    ExpectRefusal("test.data", "must hold at least one script");

    for (const char* tier : {"sim_native", "client_cosmetic", "client_native"}) {
        Reset();
        AddPackage("c_data", "test.data", tier);
        SCOPED_TRACE(tier);
        ExpectRefusal("test.data", "sim_script or sim_data");
    }
}

TEST_F(ScriptPackagesTest, ADataPackageCannotNeedAPackageThatRunsScripts) {
    AddPackage("c_data", "test.data", "sim_data", R"({"id": "test.breeze", "version": "^1.0.0"})");
    ExpectRefusal("test.data", "cannot depend on package 'test.breeze'");

    // A script package may need a data package.
    Reset();
    AddPackage("c_data", "test.data", "sim_data");
    Replace(Embers("mod.json"),
            "\"dependencies\": [",
            "\"dependencies\": [{\"id\": \"test.data\", \"version\": \"^1.0.0\"}, ");
    EXPECT_EQ(Load(m_root).modules().size(), 3u);
}

TEST_F(ScriptPackagesTest, ADataPackageGetsTheSameChecksAsAScriptPackage) {
    struct Case {
        const char* file;
        const char* from;
        const char* to;
        const char* reason;
    };
    const Case cases[] = {
        {"scripts.json", "script_package.v1", "script_package.v2", "'schema' must be"},
        {"scripts.json", "\"components\"", "\"extra\": 1, \"components\"", "extra"},
        {"scripts.json",
         "components/data.json",
         "../a_embers/components/ember.json",
         "not a plain path"},
        {"scripts.json",
         "components/data.json",
         "components/none.json",
         "no file 'components/none.json'"},
        {"components/data.json", "\"max_entities\": 8", "\"max_entities\": 0", "max_entities"},
        {"mod.json", "\"tier\"", "\"tiers\"", "mod.json"},
    };
    for (const Case& test : cases) {
        Reset();
        AddPackage("c_data", "test.data", "sim_data");
        Replace(Package("c_data", test.file), test.from, test.to);
        SCOPED_TRACE(test.to);
        ExpectRefusal("data", test.reason);
    }

    // A component id that another package owns.
    Reset();
    AddPackage("c_data", "test.data", "sim_data");
    Replace(Package("c_data", "components/data.json"),
            "\"id\": \"test.data\"",
            "\"id\": \"test.breeze\"");
    ExpectRefusal("test.data", "already declares");

    // The same id as another package.
    Reset();
    AddPackage("c_data", "test.breeze", "sim_data");
    ExpectRefusal("test.breeze", "");
}

TEST_F(ScriptPackagesTest, ALinkCannotLeadOutOfThePackage) {
    fs::remove(Embers("scripts/cool.luau"));
    std::error_code failure;
    fs::create_symlink(m_root / "b_breeze/scripts/blow.luau", Embers("scripts/cool.luau"), failure);
    if (failure) {
        GTEST_SKIP() << "this system does not let the test create a link: " << failure.message();
    }
    ExpectRefusal("a_embers", "leads out of the package");
}

TEST_F(ScriptPackagesTest, TwoPackagesCannotShareAnIdOrAComponent) {
    Replace(Embers("components/ember.json"), "\"test.ember\"", "\"test.breeze\"");
    EXPECT_EQ(Refusal(),
              "package 'test.embers' declares component 'test.breeze', which package "
              "'test.breeze' already declares");

    Reset();
    fs::copy(m_root / "b_breeze", m_root / "c_breeze", fs::copy_options::recursive);
    ExpectRefusal("test.breeze", "duplicate mod id");
}

TEST(ScriptPackageLimitTest, TheSaveLimitCoversAllPackagesTogether) {
    const auto admit = [](std::vector<std::size_t> entities, std::string& error) {
        std::vector<ScriptPackageSource> sources;
        for (std::size_t index = 0; index < entities.size(); ++index) {
            sources.push_back(LargePackage("test.p" + std::to_string(index), entities[index]));
        }
        return ScriptPackages::Admit(std::move(sources), error);
    };
    std::string error;
    const auto bytes = [&](std::vector<std::size_t> entities) {
        auto packages = admit(std::move(entities), error);
        return Need(std::move(packages), error).max_saved_bytes();
    };
    const std::size_t entity_bytes = bytes({2}) - bytes({1});
    ASSERT_GT(entity_bytes, 64u);

    // Three packages that each fit alone.
    const std::size_t third =
        (ComponentRegistry::kMaxBytes / 3 - ComponentDeclaration::kEnvelopeBytes) / entity_bytes;
    const std::size_t fits = bytes({third, third, third});
    EXPECT_LE(fits, ComponentRegistry::kMaxBytes);

    const std::size_t total = fits + 3 * 4 * entity_bytes;
    ASSERT_GT(total, ComponentRegistry::kMaxBytes);
    EXPECT_FALSE(admit({third + 4, third + 4, third + 4}, error).has_value());
    EXPECT_NE(error.find("package 'test.p2'"), std::string::npos) << error;
    EXPECT_NE(error.find(std::to_string(total) + " bytes"), std::string::npos) << error;
    EXPECT_NE(error.find(std::to_string(ComponentRegistry::kMaxBytes)), std::string::npos) << error;

    // The first package to go over is named, with the total of all.
    EXPECT_FALSE(admit({2 * third, 2 * third, 1}, error).has_value());
    EXPECT_NE(error.find("package 'test.p1'"), std::string::npos) << error;
}

TEST(ScriptPackageLimitTest, TheSaveLimitCoversTheHostsComponentsToo) {
    std::string error;
    const auto packages = Load(kFixtures);
    std::size_t needed = 0;
    for (const auto& module : packages.modules()) {
        needed += module->max_saved_bytes();
    }
    const std::size_t room =
        ComponentRegistry::kMaxBytes - needed - ComponentRegistry::kEnvelopeBytes;
    {
        GameSession session;
        ASSERT_EQ(session.RegisterModule("host", HostModule(room)), SessionModuleResult::Ok);
        ASSERT_TRUE(RegisterScriptPackages(session, packages, error)) << error;
        EXPECT_EQ(session.RegisteredComponents().max_saved_bytes(), ComponentRegistry::kMaxBytes);
    }
    {
        GameSession session;
        ASSERT_EQ(session.RegisterModule("host", HostModule(room + 1)), SessionModuleResult::Ok);
        EXPECT_FALSE(RegisterScriptPackages(session, packages, error));
        EXPECT_NE(error.find("package 'test.embers'"), std::string::npos) << error;
        EXPECT_NE(error.find("The host's own components need"), std::string::npos) << error;
        EXPECT_TRUE(session.PackageIdentities().empty());
    }
    // A size that the host does not state cannot be checked.
    {
        GameSession session;
        ASSERT_EQ(session.RegisterModule("host", HostModule(0)), SessionModuleResult::Ok);
        EXPECT_FALSE(RegisterScriptPackages(session, packages, error));
        EXPECT_NE(error.find("'host.store'"), std::string::npos) << error;
    }
    // The order of registration does not matter.
    GameSession session;
    ASSERT_TRUE(RegisterScriptPackages(session, packages, error)) << error;
    EXPECT_EQ(session.RegisterModule("host", HostModule(0)), SessionModuleResult::InvalidComponent);
    EXPECT_EQ(session.RegisterModule("host", HostModule(room + 1)),
              SessionModuleResult::LimitExceeded);
    EXPECT_EQ(session.RegisterModule("host", HostModule(room)), SessionModuleResult::Ok);
}

} // namespace
