// Mod package signatures, through the lumpack command that authors and players run.
// Every key is random and lives only inside the test's temporary directory.
#include "../../tools/lumpack/Lumpack.h"
#include "../support/UniqueTempPath.h"

#include "luminumbra_common/mods/ModSignature.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace mods = Luminumbra::Mods;
using nlohmann::json;

mods::SigningKey ThrowawayKey() {
    std::random_device random;
    mods::SigningKey key{};
    for (auto& byte : key) {
        byte = static_cast<std::uint8_t>(random());
    }
    return key;
}

void Write(const fs::path& path, std::string_view bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
    ASSERT_EQ(fs::file_size(path), bytes.size());
}

std::string Read(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

struct Result {
    int status;
    json document;
};

Result Invoke(const std::vector<fs::path>& arguments) {
    std::ostringstream output;
    const auto status = Luminumbra::Lumpack::Run(arguments, output);
    return {status, json::parse(output.str())};
}

class LumpackSignatureTest : public testing::Test {
protected:
    void SetUp() override {
        Write(package / "mod.json",
              R"({"schema":"luminumbra.mod.manifest.v1","id":"test.signed","version":"1.0.0",)"
              R"("tier":"sim_data"})");
        Write(package / "sim/rules.json", "rules");
        Write(package / "render/theme.rml", "theme");
        const auto key = ThrowawayKey();
        public_key = mods::KeyHex(mods::PublicKeyFor(key));
        Write(key_file, mods::KeyHex(key) + "\n"); // same 32-byte hex form
    }
    void TearDown() override {
        std::error_code error;
        fs::remove_all(root, error);
    }
    void Sign() const {
        const auto result = Invoke({"sign", package, key_file});
        ASSERT_EQ(result.status, 0) << result.document;
        ASSERT_EQ(result.document.at("public_key"), public_key);
    }
    void ExpectRefused() const {
        const auto validated = Invoke({"validate", package});
        EXPECT_EQ(validated.status, 1);
        ASSERT_EQ(validated.document.at("diagnostics").size(), 1u);
        EXPECT_EQ(validated.document.at("diagnostics").at(0).at("code"), "signature");
        EXPECT_EQ(validated.document.at("load_order"), json::array());
        const auto verified = Invoke({"verify", package, public_key});
        EXPECT_EQ(verified.status, 1);
        EXPECT_EQ(verified.document.at("signature"), "invalid");
    }

    const fs::path root = Luminumbra::TestSupport::CreateUniqueTempDirectory("lumpack-sign-");
    const fs::path package = root / "package";
    const fs::path signature = package / fs::path(mods::kSignatureFileName);
    const fs::path key_file = root / "author.key";
    std::string public_key;
};

TEST_F(LumpackSignatureTest, SignedPackageValidatesAndNamesItsSigner) {
    Sign();
    const auto validated = Invoke({"validate", package});
    EXPECT_EQ(validated.status, 0) << validated.document;
    EXPECT_EQ(validated.document.at("load_order"), json::array({"test.signed"}));

    const auto trusted = Invoke({"verify", package, public_key});
    EXPECT_EQ(trusted.status, 0);
    EXPECT_EQ(trusted.document.at("signature"), "trusted");

    // An unknown signer is named, so that a person can decide, but is not accepted.
    const auto other = mods::KeyHex(mods::PublicKeyFor(ThrowawayKey()));
    for (const auto& arguments : {std::vector<fs::path>{"verify", package},
                                  std::vector<fs::path>{"verify", package, other}}) {
        const auto unknown = Invoke(arguments);
        EXPECT_EQ(unknown.status, 1);
        EXPECT_EQ(unknown.document.at("signature"), "unknown_key");
        EXPECT_EQ(unknown.document.at("public_key"), public_key);
    }
    EXPECT_FALSE(fs::exists(package / "mod.signature.json.tmp"));
}

TEST_F(LumpackSignatureTest, UnsignedPackageStaysValidButNeverVerifies) {
    EXPECT_EQ(Invoke({"validate", package}).status, 0);
    const auto unsigned_package = Invoke({"verify", package, public_key});
    EXPECT_EQ(unsigned_package.status, 1);
    EXPECT_EQ(unsigned_package.document.at("signature"), "unsigned");
    // Stripping a signature cannot turn a changed package into a trusted one.
    Sign();
    Write(package / "sim/rules.json", "RULES");
    fs::remove(signature);
    EXPECT_EQ(Invoke({"verify", package, public_key}).status, 1);
}

TEST_F(LumpackSignatureTest, EveryChangeAfterSigningIsRefused) {
    Sign();
    const auto rules = package / "sim/rules.json";
    Write(rules, "RULES"); // same size
    ExpectRefused();
    Write(rules, "rules");
    EXPECT_EQ(Invoke({"validate", package}).status, 0);

    Write(package / "sim/extra.json", "added");
    ExpectRefused();
    fs::remove(package / "sim/extra.json");

    fs::rename(rules, package / "sim/renamed.json");
    ExpectRefused();
    fs::remove(package / "sim/renamed.json");
    ExpectRefused();
    Write(rules, "rules");

    const auto manifest = Read(package / "mod.json");
    Write(package / "mod.json", manifest + " ");
    ExpectRefused();
    Write(package / "mod.json", manifest);
    EXPECT_EQ(Invoke({"verify", package, public_key}).status, 0);
}

TEST_F(LumpackSignatureTest, MalformedOrForgedSignatureIsRefused) {
    Sign();
    const auto good = Read(signature);
    auto forged = json::parse(good);
    forged["public_key"] = mods::KeyHex(mods::PublicKeyFor(ThrowawayKey()));
    auto extended = json::parse(good);
    extended["note"] = "extra";
    auto wrong_schema = json::parse(good);
    wrong_schema["schema"] = "luminumbra.mod.signature.v2";
    for (const auto& bytes : {std::string(),
                              std::string("{"),
                              std::string("[]"),
                              forged.dump(),
                              extended.dump(),
                              wrong_schema.dump(),
                              good + std::string(4096, ' ')}) {
        SCOPED_TRACE(bytes.substr(0, 80));
        Write(signature, bytes);
        ExpectRefused();
    }
    // A changed package can be signed again on purpose.
    Write(package / "sim/rules.json", "new rules");
    Sign();
    EXPECT_EQ(Invoke({"validate", package}).status, 0);
}

TEST_F(LumpackSignatureTest, SigningRefusesUnusableKeysAndWritesNothing) {
    const auto inside = package / "author.key";
    fs::copy_file(key_file, inside);
    EXPECT_EQ(Invoke({"sign", package, inside}).status, 1);
    fs::remove(inside);
    const auto secret = Read(key_file);
    for (const auto& bytes : {std::string(), std::string("abc"), secret + "00", "x" + secret}) {
        Write(key_file, bytes);
        const auto result = Invoke({"sign", package, key_file});
        EXPECT_EQ(result.status, 1);
        EXPECT_EQ(result.document.at("diagnostics").at(0).at("code"), "sign");
    }
    EXPECT_EQ(Invoke({"sign", package, root / "missing.key"}).status, 1);
    EXPECT_FALSE(fs::exists(signature));
    EXPECT_EQ(Invoke({"verify", package, "not-a-key"}).status, 2);
}
} // namespace
