#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/game/SessionWorld.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/ScriptPackages.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using Luminumbra::ComponentDeclaration;
using Luminumbra::ComponentRegistry;
using Luminumbra::world::GameSession;
using Luminumbra::world::RegisterScriptPackages;
using Luminumbra::world::ScriptPackages;
using Luminumbra::world::ScriptPackageSource;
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
    source.manifest.tier = luminumbra::mods::ModTier::SimScript;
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
        {"mod.json", "sim_script", "sim_data", "sim_script"},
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

} // namespace
