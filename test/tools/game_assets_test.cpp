#include "luminumbra_client/app/GameAssets.h"

#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
namespace fs = std::filesystem;
using namespace Luminumbra::Client::App;

constexpr char kTreePack[] = "game-assets/tree-small-02/1.0.0";

class GameAssets : public ::testing::Test {
protected:
    fs::path root;
    nlohmann::json manifest;
    std::string treePack = kTreePack;

    void SetUp() override {
        root = Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra-game-assets-");
    }
    void TearDown() override {
        std::error_code error;
        fs::remove_all(root, error);
    }
    void write(const fs::path& relative, const std::string& contents) {
        fs::create_directories((root / relative).parent_path());
        std::ofstream out(root / relative, std::ios::binary);
        out << contents;
        ASSERT_TRUE(out.good());
    }
    void writeManifest() {
        write("config/game-asset-packs.json", manifest.dump());
    }
    void makePack(const std::string& version = "1.0.0") {
        treePack = "game-assets/tree-small-02/" + version;
        auto files = nlohmann::json::array();
        auto add = [&](const std::string& relative) {
            const auto path = fs::path(treePack) / relative;
            write(path, "fixture");
            files.push_back(
                {{"path", relative}, {"size", 7}, {"sha256", AssetFileSha256(root / path)}});
        };
        for (const std::string part : {"trunk", "branches", "leaves"})
            for (const std::string lod : {"", ".lod1", ".lod2"})
                add("data/models/trees/tree_small_02_" + part + lod + ".lmesh");
        for (const std::string part : {"trunk", "branch", "leaves"})
            for (const std::string map : {"albedo", "normal", "arm"})
                add("data/textures/models/tree_" + part + "_" + map + "_512.ltex");
        manifest = {{"schema", "luminumbra.game.asset-packs.v1"},
                    {"packs",
                     {{"tree-small-02-runtime",
                       {{"version", version}, {"install_dir", treePack}, {"files", files}}}}}};
        writeManifest();
    }
};

TEST_F(GameAssets, Sha256MatchesPublishedVectorsIncludingPaddingBoundaries) {
    const std::pair<std::string, std::string> cases[] = {
        {"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
        {"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
         "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
        {std::string(1000000, 'a'),
         "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"}};
    for (const auto& [input, expected] : cases) {
        write("digest-input", input);
        EXPECT_EQ(AssetFileSha256(root / "digest-input"), expected);
    }
}

TEST_F(GameAssets, CompletePackVerifiesAndSameLengthCorruptionIsRefused) {
    makePack();
    EXPECT_TRUE(VerifyGameAssets(root).empty());
    const fs::path mesh = fs::path(treePack) / "data/models/trees/tree_small_02_trunk.lmesh";
    write(mesh, "changed");
    const auto refusal = VerifyGameAssets(root);
    EXPECT_NE(refusal.find("corrupt"), std::string::npos);
    EXPECT_NE(refusal.find("tools/assets/acquire.py"), std::string::npos);
    std::ifstream stream(root / mesh);
    std::string bytes;
    stream >> bytes;
    EXPECT_EQ(bytes, "changed");
}

TEST_F(GameAssets, OptionalFoliageMustBeCompleteAndPinnedWhenPresent) {
    makePack();
    EXPECT_TRUE(VerifyGameAssets(root).empty());
    EXPECT_EQ(FoliageDirectory(root), root / "data/common/foliage");
    const fs::path pack = "game-assets/foliage/1.0.0";
    const auto base = pack / "data/common/foliage";
    write(base / "species/fixture.json", "fixture");
    EXPECT_FALSE(VerifyGameAssets(root).empty());
    auto files = nlohmann::json::array();
    for (const std::string name : {"species/fixture.json", "scatter_set.json"}) {
        write(base / name, "fixture");
        files.push_back({{"path", "data/common/foliage/" + name},
                         {"size", 7},
                         {"sha256", AssetFileSha256(root / base / name)}});
    }
    manifest["packs"]["foliage-profiles"] = {
        {"version", "1.0.0"}, {"install_dir", pack.generic_string()}, {"files", files}};
    writeManifest();
    EXPECT_TRUE(VerifyGameAssets(root).empty());
    EXPECT_EQ(FoliageDirectory(root), root / base);
    write(base / "species/extra.json", "fixture");
    EXPECT_FALSE(VerifyGameAssets(root).empty());
    EXPECT_EQ(FoliageDirectory(root), root / "data/common/foliage");
    fs::remove(root / base / "species/extra.json");
    write(base / "species/fixture.json", "changed");
    EXPECT_FALSE(VerifyGameAssets(root).empty());
    fs::remove(root / base / "species/fixture.json");
    EXPECT_FALSE(VerifyGameAssets(root).empty());
}

// A new pack release is pinned by data alone: the client follows the pin's version.
TEST_F(GameAssets, RepinnedPacksAreFollowedWithoutCodeChanges) {
    EXPECT_EQ(TreePackId(root), kDefaultTreePackId);
    makePack("1.1.0");
    EXPECT_TRUE(VerifyGameAssets(root).empty());
    EXPECT_EQ(TreePackId(root), "tree-small-02/1.1.0");

    const fs::path pack = "game-assets/foliage/1.2.3";
    const auto base = pack / "data/common/foliage";
    auto files = nlohmann::json::array();
    for (const std::string name : {"species/fixture.json", "scatter_set.json"}) {
        write(base / name, "fixture");
        files.push_back({{"path", "data/common/foliage/" + name},
                         {"size", 7},
                         {"sha256", AssetFileSha256(root / base / name)}});
    }
    manifest["packs"]["foliage-profiles"] = {
        {"version", "1.2.3"}, {"install_dir", pack.generic_string()}, {"files", files}};
    writeManifest();
    EXPECT_TRUE(VerifyGameAssets(root).empty());
    EXPECT_EQ(FoliageDirectory(root), root / base);
}

TEST_F(GameAssets, PinVersionAndInstallDirectoryMustAgree) {
    makePack("1.1.0");
    auto& pack = manifest["packs"]["tree-small-02-runtime"];
    for (const std::string dir : {"game-assets/tree-small-02/1.0.0",
                                  "game-assets/other/1.1.0",
                                  "game-assets/tree-small-02/1.1.0/.."}) {
        pack["install_dir"] = dir;
        writeManifest();
        EXPECT_NE(VerifyGameAssets(root).find("Unsupported"), std::string::npos) << dir;
        EXPECT_EQ(TreePackId(root), kDefaultTreePackId) << dir;
    }
    for (const std::string version : {"1.1", "1.01.0", "1.1.0-rc1", "01.1.0", "1.1.0.0", ""}) {
        pack["version"] = version;
        pack["install_dir"] = "game-assets/tree-small-02/" + version;
        writeManifest();
        EXPECT_NE(VerifyGameAssets(root).find("Unsupported"), std::string::npos) << version;
    }
}

TEST_F(GameAssets, InstalledFoliageWithoutAPinIsRefused) {
    makePack();
    write("game-assets/foliage/1.4.0/data/common/foliage/scatter_set.json", "fixture");
    EXPECT_NE(VerifyGameAssets(root).find("not pinned"), std::string::npos);
    EXPECT_EQ(FoliageDirectory(root), root / "data/common/foliage");
}

TEST_F(GameAssets, MissingManifestOrLodCannotBecomeAValidPack) {
    EXPECT_FALSE(VerifyGameAssets(root).empty());
    makePack();
    auto& files = manifest["packs"]["tree-small-02-runtime"]["files"];
    files[1]["path"] = "extra";
    write(fs::path(treePack) / "extra", "fixture");
    writeManifest();
    EXPECT_NE(VerifyGameAssets(root).find("omits a required tree mesh LOD"), std::string::npos);
}

TEST_F(GameAssets, FuturePackAndTraversalAreRefused) {
    makePack();
    auto& pack = manifest["packs"]["tree-small-02-runtime"];
    pack["version"] = "2.0.0";
    writeManifest();
    EXPECT_NE(VerifyGameAssets(root).find("Unsupported"), std::string::npos);
    pack["version"] = "1.0.0";
    pack["files"][0]["path"] = "../escape";
    writeManifest();
    EXPECT_NE(VerifyGameAssets(root).find("Invalid path"), std::string::npos);
}

TEST_F(GameAssets, RedirectedPackAncestorCannotVerifyOutsideContent) {
    makePack();
    const auto source = root / "game-assets";
    const auto outside = root / "outside";
    fs::rename(source, outside);
#ifdef _WIN32
    // NTFS junction creation works without privileged symbolic-link permission.
    ASSERT_EQ(root.wstring().find_first_of(L"\"%\r\n"), std::wstring::npos);
    const auto command = L"cmd.exe /d /c mklink /j \"" + source.wstring() + L"\" \"" +
                         outside.wstring() + L"\" >nul";
    ASSERT_EQ(_wsystem(command.c_str()), 0);
#else
    fs::create_directory_symlink(outside, source);
#endif
    const auto refusal = VerifyGameAssets(root);
    EXPECT_NE(refusal.find("symbolic link or reparse point"), std::string::npos);
    fs::remove(source);
    fs::rename(outside, source);
    EXPECT_TRUE(VerifyGameAssets(root).empty());
}
TEST_F(GameAssets, KitPacksAreOptionalButNeverPartial) {
    // No kit directory: the manifest is not even read.
    EXPECT_TRUE(InstalledKitPacks(root).empty());
    makePack();
    const std::string location = "game-assets/kits/plants/2.1.0";
    const auto pin = [&](const std::string& directory) {
        write(fs::path(location) / "kit.json", "{}");
        manifest["packs"]["plants-kit"] = {
            {"version", "2.1.0"},
            {"install_dir", directory},
            {"required", true},
            {"files",
             {{{"path", "kit.json"},
               {"size", 2},
               {"sha256", AssetFileSha256(root / location / "kit.json")}}}}};
        writeManifest();
    };
    pin(location);
    // The tree pack is not a kit and stays out of the list.
    const auto packs = InstalledKitPacks(root);
    ASSERT_EQ(packs.size(), 1u);
    EXPECT_EQ(packs[0].id, "plants-kit");
    EXPECT_EQ(packs[0].directory, root / location);

    write(fs::path(location) / "kit.json", "[]");
    EXPECT_THROW(InstalledKitPacks(root), std::runtime_error);
    write(fs::path(location) / "kit.json", "{}");
    write(fs::path(location) / "extra.txt", "x");
    EXPECT_THROW(InstalledKitPacks(root), std::runtime_error);
    fs::remove(root / location / "extra.txt");
    EXPECT_EQ(InstalledKitPacks(root).size(), 1u);

    // A path that does not follow <name>/<version> is a bad pin, not an absent kit.
    pin("game-assets/kits/plants/../plants/2.1.0");
    EXPECT_THROW(InstalledKitPacks(root), std::runtime_error);
    pin(location);
    fs::remove_all(root / location);
    EXPECT_TRUE(InstalledKitPacks(root).empty());
}

TEST_F(GameAssets, KitPackFileLimitIs1024) {
    const std::string location = "game-assets/kits/plants/2.1.0";
    auto files = nlohmann::json::array();
    const auto add = [&](int index) {
        const auto name = "p" + std::to_string(index);
        write(fs::path(location) / name, "x");
        files.push_back(
            {{"path", name}, {"size", 1}, {"sha256", AssetFileSha256(root / location / name)}});
    };
    const auto pin = [&] {
        manifest["packs"]["plants-kit"] = {
            {"version", "2.1.0"}, {"install_dir", location}, {"files", files}};
        writeManifest();
    };
    makePack();
    for (int index = 0; index < 1024; ++index)
        add(index);
    pin();
    EXPECT_EQ(InstalledKitPacks(root).size(), 1u);
    add(1024);
    pin();
    EXPECT_THROW(InstalledKitPacks(root), std::runtime_error);
}

} // namespace
