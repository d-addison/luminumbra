#include "core/Crc32.h"
#include "persistence/SaveFormatRegistry.h"
#include "persistence/SavedInputLimits.h"
#include "world/FarLodStore.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Persistence {
namespace {

using std::literals::string_view_literals::operator""sv;

// Fixed wire bytes, including independently computed IEEE CRCs. The region contains
// one edited record with id 42 and a literal-only LZ4 block.
constexpr auto kRegion = "LMR1\xff\xff\x01\0\0\0\xc0\x8a\xeb\x71"
                         "\x01\0\x2a\0\0\0\0\0\0\0\0\x01\x05\0\0\0\x06\0\0\0\x50hello"sv;

std::string GoldenFar() {
    // F2 at (-1, 2), 65 by 65, parameter hash 42. Expand only the runs of zeros.
    std::string bytes("FSD2\xff\xff\x01\0\0\0\x4e\xec\xf1\xea"
                      "\x02\xff\xff\xff\xff\x02\0\0\0\x41\0\0\0"
                      "\x2a\0\0\0\0\0\0\0\0\x81\x10\0\0\x02\x21\0\0"sv);
    bytes.append(8450, '\0');
    for (int stream = 0; stream < 2; ++stream) {
        bytes.append("\x81\x10\0\0\x81\x10\0\0"sv);
        bytes.append(4225, '\0');
    }
    bytes.append(20, '\0');
    return bytes;
}

constexpr auto kManifest = R"({
    "authorityRulesRevision": 25,
    "container": "LMR1",
    "container_version": 2,
    "format_crc32": 1880112122,
    "format_major": 1,
    "format_minor": 0,
    "schema": "luminumbra.persistence.world_manifest.v2",
    "terrainGenerationRevision": 1
}
)"sv;

constexpr auto kRefusal =
    "This world predates the v1.0.0 format and cannot be opened. Create a new world; migration "
    "is not supported."sv;

TEST(SaveFormatFreeze, RegionRetainsExactCompressedRecord) {
    const SaveFormatRegistry registry;
    std::vector<RegionRecord> records;
    ASSERT_EQ(registry.DecodeRegion(kRegion, records), "");
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records.front().id, 42u);
    EXPECT_EQ(records.front().flags, 1);
    EXPECT_EQ(records.front().uncompressed_size, 5u);
    EXPECT_EQ(records.front().compressed_payload, "Phello");
    std::string bytes;
    ASSERT_EQ(registry.EncodeRegion(records, bytes), "");
    EXPECT_EQ(bytes, kRegion);
    records.clear();
    ASSERT_EQ(registry.DecodeRegion(bytes, records), "");
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records.front().compressed_payload, "Phello");
    ASSERT_EQ(registry.EncodeRegion(records, bytes), "");
    EXPECT_EQ(bytes, kRegion);
}

TEST(SaveFormatFreeze, FarTileRetainsExactStreams) {
    const SaveFormatRegistry registry;
    const auto golden = GoldenFar();
    World::FarLodTile tile;
    ASSERT_EQ(registry.DecodeFar(golden, tile), "");
    EXPECT_EQ(tile.tier, World::FarLodTier::F2);
    EXPECT_EQ(tile.rx, -1);
    EXPECT_EQ(tile.rz, 2);
    EXPECT_EQ(tile.params_hash, 42u);
    EXPECT_EQ(tile.height_q.size(), 4225u);
    std::string bytes;
    ASSERT_EQ(registry.EncodeFar(tile, bytes), "");
    EXPECT_EQ(bytes, golden);
    World::FarLodTile restored;
    ASSERT_EQ(registry.DecodeFar(bytes, restored), "");
    EXPECT_EQ(restored.material, tile.material);
    EXPECT_EQ(restored.flags, tile.flags);
    ASSERT_EQ(registry.EncodeFar(restored, bytes), "");
    EXPECT_EQ(bytes, golden);
}

TEST(SaveFormatFreeze, ManifestRetainsCanonicalJsonAndChecksum) {
    const SaveFormatRegistry registry;
    nlohmann::json document;
    ASSERT_EQ(registry.DecodeManifest(kManifest, document), "");
    EXPECT_EQ(document.at("format_major"), 1);
    EXPECT_EQ(document.at("format_minor"), 0);
    EXPECT_EQ(document.at("authorityRulesRevision"), 25);
    std::string bytes;
    ASSERT_EQ(registry.EncodeManifest(document, bytes), "");
    EXPECT_EQ(bytes, kManifest);
    nlohmann::json restored;
    ASSERT_EQ(registry.DecodeManifest(bytes, restored), "");
    EXPECT_EQ(restored, document);
    ASSERT_EQ(registry.EncodeManifest(restored, bytes), "");
    EXPECT_EQ(bytes, kManifest);
}

TEST(SaveFormatFreeze, LegacyAndExplicitZeroMajorRefuseBeforePublication) {
    const FormatGate legacy{SaveFormatPolicy::Legacy};
    const FormatGate stable{SaveFormatPolicy::Stable};
    const SaveFormatRegistry registry;
    constexpr auto old_region = "LMR1\x02\0\0\0"sv;
    constexpr auto old_far = "FSD2\x03\0"sv;
    std::uint32_t checksum = 0;
    EXPECT_EQ(legacy.ReadPrefix(SaveArtifact::Region, old_region, checksum), "");
    EXPECT_EQ(legacy.ReadPrefix(SaveArtifact::FarOverlay, old_far, checksum), "");
    const nlohmann::json metadata = {{"container_version", 2}};
    EXPECT_EQ(legacy.CheckMetadata(metadata), "");
    EXPECT_EQ(stable.CheckMetadata(metadata), kRefusal);

    std::vector<RegionRecord> records(1);
    records.front().id = 81;
    EXPECT_EQ(registry.DecodeRegion(old_region, records), kRefusal);
    std::string zero_major(kRegion);
    zero_major.at(6) = 0;
    EXPECT_EQ(registry.DecodeRegion(zero_major, records), kRefusal);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records.front().id, 81u);

    World::FarLodTile tile;
    tile.rx = 17;
    const std::string old_payload = std::string(old_far) + GoldenFar().substr(14);
    EXPECT_EQ(registry.DecodeFar(old_payload, tile), kRefusal);
    auto zero_far = GoldenFar();
    zero_far.at(6) = 0;
    EXPECT_EQ(registry.DecodeFar(zero_far, tile), kRefusal);
    EXPECT_EQ(tile.rx, 17);

    nlohmann::json target = "original";
    auto obsolete = nlohmann::json::parse(kManifest);
    obsolete.erase("format_major");
    obsolete.erase("format_minor");
    obsolete.erase("format_crc32");
    EXPECT_EQ(registry.DecodeManifest(obsolete.dump(), target), kRefusal);
    obsolete["format_major"] = 0;
    obsolete["format_minor"] = 99;
    EXPECT_EQ(registry.DecodeManifest(obsolete.dump(), target), kRefusal);
    EXPECT_EQ(target, "original");
}

TEST(SaveFormatFreeze, FutureHeadersRefuseWithoutReplacingDecodedState) {
    const SaveFormatRegistry registry;
    std::vector<RegionRecord> records;
    ASSERT_EQ(registry.DecodeRegion(kRegion, records), "");
    for (const auto offset : {6u, 8u}) {
        std::string newer(kRegion);
        newer.at(offset) = 2;
        EXPECT_NE(registry.DecodeRegion(newer, records).find("unsupported future"),
                  std::string::npos);
        ASSERT_EQ(records.size(), 1u);
        EXPECT_EQ(records.front().id, 42u);
    }
    World::FarLodTile tile;
    tile.rz = -7;
    auto far = GoldenFar();
    far.at(8) = 1;
    EXPECT_NE(registry.DecodeFar(far, tile).find("unsupported future"), std::string::npos);
    EXPECT_EQ(tile.rz, -7);
    auto future = nlohmann::json::parse(kManifest);
    future["format_major"] = 2;
    nlohmann::json target = "unchanged";
    EXPECT_NE(registry.DecodeManifest(future.dump(), target).find("unsupported future"),
              std::string::npos);
    EXPECT_EQ(target, "unchanged");
}

SaveFormatRegistry::Migration AddManifestField(std::uint16_t minor) {
    return [minor](SaveArtifact kind, std::string& bytes) {
        nlohmann::json document;
        if (kind != SaveArtifact::Manifest ||
            !SaveFormatRegistry({1, minor}).DecodeManifest(bytes, document).empty())
            return false;
        document["extensions"].push_back(minor);
        const SaveFormatRegistry next({1, static_cast<std::uint16_t>(minor + 1)});
        return next.EncodeManifest(document, bytes).empty();
    };
}

TEST(SaveFormatFreeze, OrderedMinorStepsPreserveDataAndRejectCyclesAndDowngrades) {
    SaveFormatRegistry target({1, 2});
    ASSERT_TRUE(target.RegisterMigration(1, 2, AddManifestField(1)));
    ASSERT_TRUE(target.RegisterMigration(0, 1, AddManifestField(0)));
    EXPECT_FALSE(target.RegisterMigration(0, 1, AddManifestField(0)));
    EXPECT_FALSE(target.RegisterMigration(1, 0, AddManifestField(1)));
    EXPECT_FALSE(target.RegisterMigration(1, 1, AddManifestField(1)));
    EXPECT_FALSE(target.RegisterMigration(0, 2, AddManifestField(0)));
    std::string migrated;
    ASSERT_EQ(target.Migrate(SaveArtifact::Manifest, {1, 0}, kManifest, migrated), "");
    nlohmann::json document;
    ASSERT_EQ(target.DecodeManifest(migrated, document), "");
    EXPECT_EQ(document.at("extensions"), nlohmann::json::array({0, 1}));
    EXPECT_EQ(document.at("format_minor"), 2);
    EXPECT_EQ(document.at("authorityRulesRevision"), 25);
    std::string repeated;
    ASSERT_EQ(target.Migrate(SaveArtifact::Manifest, {1, 0}, kManifest, repeated), "");
    EXPECT_EQ(repeated, migrated);
    const SaveFormatRegistry frozen;
    EXPECT_NE(frozen.DecodeManifest(migrated, document).find("unsupported future"),
              std::string::npos);
    std::string original = "original";
    EXPECT_FALSE(frozen.Migrate(SaveArtifact::Manifest, {1, 2}, migrated, original).empty());
    EXPECT_FALSE(target.Migrate(SaveArtifact::Manifest, {2, 0}, kManifest, original).empty());
    EXPECT_EQ(target.Migrate(SaveArtifact::Manifest, {0, 9}, kManifest, original), kRefusal);
    EXPECT_EQ(original, "original");
}

TEST(SaveFormatFreeze, MissingFailedThrowingAndCorruptStepsNeverPublish) {
    for (int mode = 0; mode < 5; ++mode) {
        SCOPED_TRACE(mode);
        SaveFormatRegistry target({1, 2});
        ASSERT_TRUE(target.RegisterMigration(0, 1, AddManifestField(0)));
        if (mode != 0) {
            ASSERT_TRUE(target.RegisterMigration(1, 2, [mode](SaveArtifact, std::string& bytes) {
                if (mode == 1)
                    return true; // Wrong output minor.
                bytes = "bad";
                if (mode == 2)
                    throw std::runtime_error("failed step");
                return mode == 3;
            }));
        }
        std::string output = "original";
        EXPECT_FALSE(target.Migrate(SaveArtifact::Manifest, {1, 0}, kManifest, output).empty());
        EXPECT_EQ(output, "original");
    }
    SaveFormatRegistry target({1, 1});
    bool called = false;
    ASSERT_TRUE(target.RegisterMigration(0, 1, [&called](SaveArtifact, std::string&) {
        called = true;
        return true;
    }));
    std::string damaged(kRegion);
    damaged.back() ^= 1;
    const auto original = damaged;
    EXPECT_FALSE(target.Migrate(SaveArtifact::Region, {1, 0}, damaged, damaged).empty());
    EXPECT_FALSE(called);
    EXPECT_EQ(damaged, original);
}

void ExpectCorrupt(SaveArtifact kind, std::string_view bytes) {
    const SaveFormatRegistry registry;
    std::string output = "unchanged";
    EXPECT_FALSE(registry.Migrate(kind, kFrozenSaveVersion, bytes, output).empty());
    EXPECT_EQ(output, "unchanged");
}

void ExerciseMutations(SaveArtifact kind, std::string_view golden) {
    for (std::size_t length = 0; length < std::min<std::size_t>(golden.size(), 80); ++length) {
        SCOPED_TRACE(length);
        ExpectCorrupt(kind, golden.substr(0, length));
    }
    ExpectCorrupt(kind, golden.substr(0, golden.size() - 1));
    ExpectCorrupt(kind, std::string(golden) + "junk");
    ExpectCorrupt(kind, std::string(golden.size(), '\0'));
    ExpectCorrupt(kind, std::string(golden.size(), static_cast<char>(0xff)));
    std::uint32_t state = 0x531ac877u;
    for (unsigned iteration = 0; iteration < 256; ++iteration) {
        SCOPED_TRACE(iteration);
        state = state * 1664525u + 1013904223u;
        std::string damaged(golden);
        const auto offset = iteration < 14 ? iteration : state % damaged.size();
        damaged.at(offset) ^= static_cast<char>(1u << (state >> 29));
        ExpectCorrupt(kind, damaged);
    }
}

TEST(SaveFormatFreeze, DeterministicTruncationAndBitFlipCorpus) {
    ExerciseMutations(SaveArtifact::Region, kRegion);
    ExerciseMutations(SaveArtifact::FarOverlay, GoldenFar());
    ExerciseMutations(SaveArtifact::Manifest, kManifest);
}

// Repair the outer checksum to exercise the parsers beneath it.
void RestoreChecksum(std::string& bytes) {
    Core::Crc32Accumulator crc;
    crc.Update(bytes.data() + 14, bytes.size() - 14);
    for (unsigned i = 0; i < 4; ++i) {
        bytes.at(10 + i) = static_cast<char>((crc.Value() >> (i * 8)) & 0xffu);
    }
}

TEST(SaveFormatFreeze, RegionAdmitsOnlyMatchingStableFarRecords) {
    // One F2 record with an extended LZ4 literal length of 15 + 66 * 255 + 135.
    std::string golden("LMR1\xff\xff\x01\0\0\0\x05\x85\xb6\xb0"
                       "\x01\0\xff\xff\x5f\0\0\x08\0\0\x02\0"
                       "\x54\x42\0\0\x98\x42\0\0\xf0"sv);
    golden.append(66, static_cast<char>(0xff));
    golden.push_back(static_cast<char>(135));
    const auto far_offset = golden.size();
    golden.append(GoldenFar());
    const SaveFormatRegistry registry;
    std::vector<RegionRecord> records;
    ASSERT_EQ(registry.DecodeRegion(golden, records), "");
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records.front().lod_level, 2);
    std::string saved;
    ASSERT_EQ(registry.EncodeRegion(records, saved), "");
    EXPECT_EQ(saved, golden);
    ASSERT_EQ(registry.DecodeRegion(saved, records), "");
    ASSERT_EQ(records.size(), 1u);
    const auto previous = records.front().compressed_payload;
    saved.at(far_offset + 4) = 3;
    saved.at(far_offset + 5) = 0;
    RestoreChecksum(saved);
    EXPECT_EQ(registry.DecodeRegion(saved, records), kRefusal);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records.front().compressed_payload, previous);
    golden.at(16) ^= 1;
    RestoreChecksum(golden);
    ExpectCorrupt(SaveArtifact::Region, golden);
}

TEST(SaveFormatFreeze, CorrectChecksumCannotAuthorizeInvalidCountsOrCompressedBytes) {
    for (const auto offset : {14u, 26u, 30u, 34u}) {
        std::string region(kRegion);
        region.replace(offset, 4, 4, static_cast<char>(0xff));
        RestoreChecksum(region);
        ExpectCorrupt(SaveArtifact::Region, region);
    }
    auto far = GoldenFar();
    for (const auto offset : {23u, 36u, 40u, 16960u}) {
        auto damaged = far;
        damaged.replace(offset, 4, 4, static_cast<char>(0xff));
        RestoreChecksum(damaged);
        ExpectCorrupt(SaveArtifact::FarOverlay, damaged);
    }
    far.push_back('x');
    RestoreChecksum(far);
    ExpectCorrupt(SaveArtifact::FarOverlay, far);
}

TEST(SaveFormatFreeze, ManifestRejectsMalformedUnboundedAndAmbiguousDocuments) {
    for (const auto malformed : {"{"sv,
                                 "[]"sv,
                                 "{\"schema\":\"\xc0\xaf\"}"sv,
                                 "{\"format_major\":1e99999}"sv,
                                 "null\0trailing"sv}) {
        ExpectCorrupt(SaveArtifact::Manifest, malformed);
    }
    std::string bad_utf8(kManifest);
    bad_utf8.at(bad_utf8.find("LMR1")) = static_cast<char>(0xff);
    ExpectCorrupt(SaveArtifact::Manifest, bad_utf8);
    ExpectCorrupt(SaveArtifact::Manifest, std::string(10000, '['));
    ExpectCorrupt(SaveArtifact::Manifest, std::string(SavedInputLimits::kManifestBytes + 1, ' '));
    ExpectCorrupt(SaveArtifact::Manifest, std::string(kManifest) + '\0');
    ExpectCorrupt(SaveArtifact::Manifest,
                  "{\"format_major\":0," + std::string(kManifest.substr(1)));
    auto invalid = nlohmann::json::parse(kManifest);
    invalid["format_minor"] = 65536;
    ExpectCorrupt(SaveArtifact::Manifest, invalid.dump());
    invalid["format_minor"] = 0;
    invalid["authorityRulesRevision"] = 26;
    ExpectCorrupt(SaveArtifact::Manifest, invalid.dump(4) + "\n");
}

} // namespace
} // namespace Luminumbra::Persistence
