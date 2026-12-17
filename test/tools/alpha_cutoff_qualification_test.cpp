// Qualifies the importer's authored-cutoff alpha coverage (`--alpha-cutoff`) against
// independent arithmetic: exact integer thresholds, an achievable-count oracle for the
// first generated mip, bounded drift on deeper mips, refusals that precede every output
// file, and pinned bytes for cutoff and legacy conversions.
#include "../support/UniqueTempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

// stb declarations only; the implementation is compiled into asset_processor.cpp.
#include "stb_image.h"
#include "stb_image_write.h"

int asset_processor_main(int argc, char* argv[]);
bool process_material_texture_with_cutoff(const std::string& input_path,
                                          const std::string& output_path,
                                          uint32_t target_size,
                                          bool emit_preview_png,
                                          bool normal_map,
                                          const std::string& alpha_mask,
                                          bool material_mips,
                                          bool linear_data,
                                          float alpha_cutoff);

namespace {

class TempDirectory {
public:
    TempDirectory() {
        path_ = Luminumbra::TestSupport::CreateUniqueTempDirectory("luminumbra_alpha_cutoff_");
    }

    ~TempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    const std::filesystem::path& path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

int Import(std::vector<std::string> arguments) {
    arguments.insert(arguments.begin(), "asset_processor");
    std::vector<char*> argv;
    for (auto& argument : arguments) {
        argv.push_back(argument.data());
    }
    return asset_processor_main(static_cast<int>(argv.size()), argv.data());
}

std::string FileBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}

uint64_t Fnv1a(const std::string& bytes) {
    uint64_t checksum = 14695981039346656037ull;
    for (const char ch : bytes) {
        checksum = (checksum ^ static_cast<unsigned char>(ch)) * 1099511628211ull;
    }
    return checksum;
}

struct Rgba {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;

    size_t texels() const {
        return static_cast<size_t>(width) * height;
    }
};

void WritePng(const std::filesystem::path& path, const Rgba& image) {
    ASSERT_NE(stbi_write_png(path.string().c_str(),
                             static_cast<int>(image.width),
                             static_cast<int>(image.height),
                             4,
                             image.pixels.data(),
                             static_cast<int>(image.width) * 4),
              0);
}

uint32_t Mix(uint32_t value) {
    value += 0x9E3779B9u;
    value = (value ^ (value >> 16)) * 0x85EBCA6Bu;
    value = (value ^ (value >> 13)) * 0xC2B2AE35u;
    return value ^ (value >> 16);
}

// Every channel, alpha included, is an independent hash of the texel index.
Rgba NoiseImage(uint32_t width, uint32_t height, uint32_t seed) {
    Rgba image{width, height, std::vector<uint8_t>(static_cast<size_t>(width) * height * 4)};
    for (size_t i = 0; i < image.pixels.size(); ++i) {
        image.pixels[i] = static_cast<uint8_t>(Mix(static_cast<uint32_t>(i) + seed * 977u) & 255u);
    }
    return image;
}

// A soft-edged cutout: opaque plateau, linear falloff, transparent corners.
Rgba BlobImage(uint32_t size) {
    Rgba image{size, size, std::vector<uint8_t>(static_cast<size_t>(size) * size * 4)};
    for (uint32_t y = 0; y < size; ++y) {
        for (uint32_t x = 0; x < size; ++x) {
            const int dx = static_cast<int>(x) * 2 + 1 - static_cast<int>(size);
            const int dy = static_cast<int>(y) * 2 + 1 - static_cast<int>(size);
            const int distance = (dx * dx + dy * dy) * 255 / static_cast<int>(size * size);
            const size_t at = (static_cast<size_t>(y) * size + x) * 4;
            image.pixels[at] = static_cast<uint8_t>(x * 255 / (size - 1));
            image.pixels[at + 1] = static_cast<uint8_t>(y * 255 / (size - 1));
            image.pixels[at + 2] = 96;
            image.pixels[at + 3] = static_cast<uint8_t>(std::clamp(765 - distance * 2, 0, 255));
        }
    }
    return image;
}

Rgba UniformAlphaImage(uint32_t size, uint8_t alpha) {
    Rgba image{size, size, std::vector<uint8_t>(static_cast<size_t>(size) * size * 4)};
    for (size_t i = 0; i < image.texels(); ++i) {
        image.pixels[i * 4] = 200;
        image.pixels[i * 4 + 1] = 120;
        image.pixels[i * 4 + 2] = 40;
        image.pixels[i * 4 + 3] = alpha;
    }
    return image;
}

// Parses the LTEX v1 layout independently of the importer: a 17-byte header, then
// RGBA8 mips from the full size down to 1x1, each level halving with a floor of one.
Rgba ReadLtexMip(const std::string& bytes, size_t mip_index, size_t* mip_count_out) {
    if (bytes.size() < 17 || bytes.compare(0, 4, "LTEX") != 0) {
        throw std::runtime_error("not an LTEX file");
    }
    const auto u16 = [&](size_t at) {
        return static_cast<uint32_t>(static_cast<unsigned char>(bytes[at])) |
               static_cast<uint32_t>(static_cast<unsigned char>(bytes[at + 1])) << 8;
    };
    const auto u32 = [&](size_t at) {
        return u16(at) | (u16(at + 2) << 16);
    };
    if (u16(4) != 1 || static_cast<unsigned char>(bytes[16]) != 4) {
        throw std::runtime_error("unexpected LTEX version or channels");
    }
    const size_t mip_count = u16(6);
    uint32_t width = u32(8);
    uint32_t height = u32(12);
    size_t offset = 17;
    for (size_t level = 0; level < mip_count; ++level) {
        const size_t size = static_cast<size_t>(width) * height * 4;
        if (offset + size > bytes.size()) {
            throw std::runtime_error("truncated LTEX");
        }
        if (level == mip_index) {
            Rgba mip{width, height, {}};
            mip.pixels.assign(reinterpret_cast<const uint8_t*>(bytes.data()) + offset,
                              reinterpret_cast<const uint8_t*>(bytes.data()) + offset + size);
            if (mip_count_out != nullptr) {
                *mip_count_out = mip_count;
            }
            return mip;
        }
        offset += size;
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
    }
    throw std::runtime_error("mip out of range");
}

struct Ltex {
    std::vector<Rgba> mips;
};

Ltex ReadLtex(const std::filesystem::path& path) {
    const std::string bytes = FileBytes(path);
    Ltex result;
    size_t mip_count = 1;
    for (size_t level = 0; level < mip_count; ++level) {
        result.mips.push_back(ReadLtexMip(bytes, level, &mip_count));
    }
    // The LTEX v1 layout has no trailing data.
    size_t total = 17;
    for (const Rgba& mip : result.mips) {
        total += mip.pixels.size();
    }
    if (total != bytes.size()) {
        throw std::runtime_error("LTEX has trailing bytes");
    }
    return result;
}

size_t ExpectedMipCount(uint32_t width, uint32_t height) {
    size_t count = 1;
    while (width > 1 || height > 1) {
        width = std::max(1u, width / 2);
        height = std::max(1u, height / 2);
        ++count;
    }
    return count;
}

// A cutoff as authored, with its exact byte threshold: alpha byte >= ceil(255 * n / d).
struct Decimal {
    std::string text;
    int numerator;
    int denominator;

    int Threshold() const {
        return (numerator * 255 + denominator - 1) / denominator;
    }
};

Decimal Percent(int percent) {
    char text[16];
    std::snprintf(text, sizeof(text), "%d.%02d", percent / 100, percent % 100);
    return {text, percent, 100};
}

size_t CountCovered(const std::vector<uint8_t>& pixels, int threshold) {
    size_t covered = 0;
    for (size_t i = 3; i < pixels.size(); i += 4) {
        covered += pixels[i] >= threshold;
    }
    return covered;
}

// Best coverage reachable by multiplying the alpha of an unscaled mip by one factor and
// rounding to bytes, measured against base_covered / base_texels in exact integers. A
// texel is covered once round(alpha * scale) >= threshold, that is alpha * scale >=
// threshold - 0.5. Ties between equally close counts resolve toward more coverage.
size_t BestAchievableCount(const std::vector<uint8_t>& unscaled,
                           int threshold,
                           size_t base_covered,
                           size_t base_texels) {
    std::vector<double> needed;
    for (size_t i = 3; i < unscaled.size(); i += 4) {
        if (unscaled[i] > 0) {
            needed.push_back((threshold - 0.5) / unscaled[i]);
        }
    }
    std::sort(needed.begin(), needed.end());
    const size_t texels = unscaled.size() / 4;
    const auto distance = [&](size_t count) {
        const long long lhs = static_cast<long long>(count) * static_cast<long long>(base_texels);
        const long long rhs = static_cast<long long>(base_covered) * static_cast<long long>(texels);
        return std::llabs(lhs - rhs);
    };
    size_t best = 0;
    for (size_t j = 0; j < needed.size(); ++j) {
        if (j + 1 < needed.size() && needed[j + 1] == needed[j]) {
            continue; // Equal factors cover together.
        }
        if (distance(j + 1) <= distance(best)) {
            best = j + 1;
        }
    }
    return best;
}

// Measured worst case on the fixtures below is three texels (soft-edged blob).
constexpr double kCoverageDriftTexels = 3.0;
constexpr size_t kMinTexelsForDriftBound = 16;

std::vector<uint8_t> Rgb(const Rgba& mip) {
    std::vector<uint8_t> rgb;
    for (size_t i = 0; i < mip.pixels.size(); ++i) {
        if (i % 4 != 3) {
            rgb.push_back(mip.pixels[i]);
        }
    }
    return rgb;
}

struct NamedImage {
    const char* name;
    Rgba image;
};

std::vector<NamedImage> CoverageFixtures() {
    return {{"noise 33x17", NoiseImage(33, 17, 1)},
            {"noise 20x20", NoiseImage(20, 20, 7)},
            {"blob 32x32", BlobImage(32)}};
}

} // namespace

// The first generated mip is built from the untouched base, so the unscaled input to
// coverage matching is observable by importing with cutoff zero (which scales nothing).
// For that level the importer must land on the best count an independent search reaches.
TEST(AlphaCutoffQualification, FirstMipMatchesTheBestAchievableCoverageOracle) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto output = temp.path() / "cutoff.ltex";
    const auto reference = temp.path() / "reference.ltex";
    for (const auto& fixture : CoverageFixtures()) {
        ASSERT_NO_FATAL_FAILURE(WritePng(input, fixture.image));
        ASSERT_EQ(Import({input.string(), reference.string(), "--srgb", "--alpha-cutoff", "0"}), 0);
        const Ltex unscaled = ReadLtex(reference);
        ASSERT_GE(unscaled.mips.size(), 2u);
        for (const int percent : {1, 2, 5, 10, 25, 50, 75, 90, 99}) {
            const Decimal cutoff = Percent(percent);
            SCOPED_TRACE(std::string(fixture.name) + " cutoff " + cutoff.text);
            ASSERT_EQ(
                Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", cutoff.text}),
                0);
            const Ltex result = ReadLtex(output);
            ASSERT_EQ(result.mips.size(),
                      ExpectedMipCount(fixture.image.width, fixture.image.height));
            const size_t base_covered = CountCovered(fixture.image.pixels, cutoff.Threshold());
            EXPECT_EQ(CountCovered(result.mips[1].pixels, cutoff.Threshold()),
                      BestAchievableCount(unscaled.mips[1].pixels,
                                          cutoff.Threshold(),
                                          base_covered,
                                          fixture.image.texels()));
        }
    }
}

TEST(AlphaCutoffQualification, SeparatesAdjacentCoverageStepsAtLowCutoffs) {
    TempDirectory temp;
    const auto input = temp.path() / "stripes.png";
    const auto output = temp.path() / "stripes.ltex";
    // At byte threshold one, both filtered alpha values can cross the threshold
    // between consecutive multiples of 1/256. Half coverage is still attainable.
    Rgba stripes{4, 2, {}};
    for (size_t i = 0; i < stripes.texels(); ++i)
        stripes.pixels.insert(stripes.pixels.end(),
                              {20, 100, 40, static_cast<uint8_t>(i % 2 ? 0 : 180)});
    ASSERT_NO_FATAL_FAILURE(WritePng(input, stripes));
    ASSERT_EQ(Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", "0.0025"}), 0);
    const auto result = ReadLtex(output);
    ASSERT_EQ(result.mips.size(), 3u);
    EXPECT_EQ(result.mips[0].pixels, stripes.pixels);
    EXPECT_EQ(CountCovered(result.mips[1].pixels, 1), 1u);
    EXPECT_EQ(CountCovered(result.mips[2].pixels, 1), 1u);
}

// Deeper levels compound earlier scaling and symmetric texels share a scale factor, so
// only their drift from the base coverage is bounded: within kCoverageDriftTexels of the
// base fraction, for every level of at least 4x4 texels. Without coverage matching the
// drift is several times larger on these fixtures.
TEST(AlphaCutoffQualification, EveryMipStaysWithinTheStatedCoverageDrift) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto output = temp.path() / "cutoff.ltex";
    for (const auto& fixture : CoverageFixtures()) {
        ASSERT_NO_FATAL_FAILURE(WritePng(input, fixture.image));
        for (const int percent : {10, 25, 50, 75, 90}) {
            const Decimal cutoff = Percent(percent);
            SCOPED_TRACE(std::string(fixture.name) + " cutoff " + cutoff.text);
            ASSERT_EQ(
                Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", cutoff.text}),
                0);
            const Ltex result = ReadLtex(output);
            const double base_fraction =
                static_cast<double>(CountCovered(fixture.image.pixels, cutoff.Threshold())) /
                static_cast<double>(fixture.image.texels());
            ASSERT_GT(base_fraction, 0.0);
            ASSERT_LT(base_fraction, 1.0);
            for (size_t level = 1; level < result.mips.size(); ++level) {
                const Rgba& mip = result.mips[level];
                if (mip.texels() < kMinTexelsForDriftBound) {
                    continue; // A few texels cannot express a fractional coverage.
                }
                SCOPED_TRACE("mip " + std::to_string(level));
                const double covered =
                    static_cast<double>(CountCovered(mip.pixels, cutoff.Threshold()));
                EXPECT_LE(std::abs(covered - base_fraction * static_cast<double>(mip.texels())),
                          kCoverageDriftTexels);
            }
        }
    }
}

// Coverage matching scales alpha only: level zero is the source verbatim, and the first
// generated level, which is filtered from that untouched base, keeps the color bytes of
// the unscaled cutoff-zero conversion. Deeper color is filtered from already scaled
// alpha, and the importer's resampler weights color by alpha, so it may differ by a
// rounding step; it is deliberately not pinned here.
TEST(AlphaCutoffQualification, CutoffScalingLeavesBaseLevelAndFirstMipColorUntouched) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto output = temp.path() / "cutoff.ltex";
    const auto reference = temp.path() / "reference.ltex";
    for (const auto& fixture : CoverageFixtures()) {
        ASSERT_NO_FATAL_FAILURE(WritePng(input, fixture.image));
        ASSERT_EQ(Import({input.string(), reference.string(), "--srgb", "--alpha-cutoff", "0"}), 0);
        const Ltex unscaled = ReadLtex(reference);
        for (const int percent : {25, 50, 75}) {
            const Decimal cutoff = Percent(percent);
            SCOPED_TRACE(std::string(fixture.name) + " cutoff " + cutoff.text);
            ASSERT_EQ(
                Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", cutoff.text}),
                0);
            const Ltex result = ReadLtex(output);
            ASSERT_EQ(result.mips.size(), unscaled.mips.size());
            EXPECT_EQ(result.mips[0].pixels, fixture.image.pixels);
            bool alpha_changed = false;
            for (size_t level = 0; level < result.mips.size(); ++level) {
                EXPECT_EQ(result.mips[level].width, unscaled.mips[level].width);
                EXPECT_EQ(result.mips[level].height, unscaled.mips[level].height);
                if (level <= 1) {
                    EXPECT_EQ(Rgb(result.mips[level]), Rgb(unscaled.mips[level]))
                        << "mip " << level;
                }
                alpha_changed =
                    alpha_changed || result.mips[level].pixels != unscaled.mips[level].pixels;
            }
            EXPECT_TRUE(alpha_changed); // The scaling really ran.
        }
    }
}

// A zero cutoff keeps every texel and leaves alpha unscaled, so it must equal the plain
// material conversion byte for byte, however the zero is spelled.
TEST(AlphaCutoffQualification, ZeroCutoffEqualsTheUnscaledMaterialConversion) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto plain = temp.path() / "plain.ltex";
    const auto zero = temp.path() / "zero.ltex";
    ASSERT_NO_FATAL_FAILURE(WritePng(input, NoiseImage(20, 12, 3)));
    ASSERT_EQ(Import({input.string(), plain.string(), "--srgb"}), 0);
    for (const char* text : {"0", "0.0", "0.000"}) {
        SCOPED_TRACE(text);
        ASSERT_EQ(Import({input.string(), zero.string(), "--srgb", "--alpha-cutoff", text}), 0);
        EXPECT_EQ(FileBytes(zero), FileBytes(plain));
    }
}

// The threshold is a byte comparison against the authored decimal. A uniform-alpha image
// covers entirely or not at all, so every generated mip must stay on the same side of the
// exact integer threshold: one byte below it uncovered, the threshold byte covered.
TEST(AlphaCutoffQualification, ByteThresholdMatchesTheAuthoredDecimalExactly) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto output = temp.path() / "cutoff.ltex";
    std::vector<Decimal> cutoffs;
    for (int percent = 1; percent <= 100; ++percent) {
        cutoffs.push_back(Percent(percent));
    }
    cutoffs.push_back({"0.001", 1, 1000});
    cutoffs.push_back({"0.004", 4, 1000});
    cutoffs.push_back({"0.005", 5, 1000});
    cutoffs.push_back({"0.996", 996, 1000});
    cutoffs.push_back({"0.999", 999, 1000});
    for (const Decimal& cutoff : cutoffs) {
        const int threshold = cutoff.Threshold();
        ASSERT_GE(threshold, 1);
        ASSERT_LE(threshold, 255);
        for (const int alpha : {threshold - 1, threshold}) {
            const bool covered = alpha >= threshold;
            SCOPED_TRACE("cutoff " + cutoff.text + " alpha " + std::to_string(alpha));
            ASSERT_NO_FATAL_FAILURE(
                WritePng(input, UniformAlphaImage(4, static_cast<uint8_t>(alpha))));
            ASSERT_EQ(
                Import({input.string(), output.string(), "--srgb", "--alpha-cutoff", cutoff.text}),
                0);
            const Ltex result = ReadLtex(output);
            ASSERT_EQ(result.mips.size(), 3u);
            for (size_t level = 1; level < result.mips.size(); ++level) {
                EXPECT_EQ(CountCovered(result.mips[level].pixels, threshold),
                          covered ? result.mips[level].texels() : 0u)
                    << "mip " << level;
            }
        }
    }
}

// The reference level is the resized image, so coverage follows the downsized plate,
// and the preview PNG is that same level.
TEST(AlphaCutoffQualification, ResizedBaseIsTheCoverageReference) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto output = temp.path() / "cutoff.ltex";
    const auto plain = temp.path() / "plain.ltex";
    ASSERT_NO_FATAL_FAILURE(WritePng(input, BlobImage(32)));
    ASSERT_EQ(Import({input.string(), plain.string(), "--srgb", "16"}), 0);
    const Ltex unscaled = ReadLtex(plain);
    const Decimal cutoff = Percent(60);
    ASSERT_EQ(Import({input.string(),
                      output.string(),
                      "--srgb",
                      "--alpha-cutoff",
                      cutoff.text,
                      "16",
                      "--preview-png"}),
              0);
    const Ltex result = ReadLtex(output);
    ASSERT_EQ(result.mips.size(), 5u);
    EXPECT_EQ(result.mips[0].width, 16u);
    EXPECT_EQ(result.mips[0].height, 16u);
    EXPECT_EQ(result.mips[0].pixels, unscaled.mips[0].pixels);
    int preview_width = 0;
    int preview_height = 0;
    int preview_channels = 0;
    unsigned char* preview = stbi_load((temp.path() / "cutoff.png").string().c_str(),
                                       &preview_width,
                                       &preview_height,
                                       &preview_channels,
                                       4);
    ASSERT_NE(preview, nullptr);
    EXPECT_EQ(preview_width, 16);
    EXPECT_EQ(preview_height, 16);
    EXPECT_TRUE(std::equal(result.mips[0].pixels.begin(), result.mips[0].pixels.end(), preview));
    stbi_image_free(preview);
    const double base_fraction =
        static_cast<double>(CountCovered(result.mips[0].pixels, cutoff.Threshold())) /
        static_cast<double>(result.mips[0].texels());
    ASSERT_GT(base_fraction, 0.0);
    ASSERT_LT(base_fraction, 1.0);
    for (size_t level = 1; level < result.mips.size(); ++level) {
        if (result.mips[level].texels() < kMinTexelsForDriftBound) {
            continue;
        }
        const double covered =
            static_cast<double>(CountCovered(result.mips[level].pixels, cutoff.Threshold()));
        EXPECT_LE(
            std::abs(covered - base_fraction * static_cast<double>(result.mips[level].texels())),
            kCoverageDriftTexels)
            << "mip " << level;
    }
}

// The external-mask path keeps its half-coverage default; an explicit cutoff beside it
// selects another threshold on the same replaced alpha.
TEST(AlphaCutoffQualification, MaskCutoffSelectsTheThresholdOfTheReplacedAlpha) {
    TempDirectory temp;
    const auto input = temp.path() / "albedo.png";
    const auto mask = temp.path() / "mask.png";
    const auto output = temp.path() / "mask.ltex";
    ASSERT_NO_FATAL_FAILURE(WritePng(input, UniformAlphaImage(8, 255)));
    std::vector<uint8_t> opacity(64);
    for (size_t i = 0; i < opacity.size(); ++i) {
        opacity[i] = i % 8 < 4 ? 200 : 40; // Half the texels clear 0.5; all clear 0.1.
    }
    ASSERT_NE(stbi_write_png(mask.string().c_str(), 8, 8, 1, opacity.data(), 8), 0);

    ASSERT_EQ(Import({input.string(), output.string(), "--alpha-mask", mask.string()}), 0);
    Ltex result = ReadLtex(output);
    ASSERT_EQ(result.mips.size(), 4u);
    for (const Rgba& mip : result.mips) {
        if (mip.texels() >= 4) {
            EXPECT_EQ(CountCovered(mip.pixels, 128), mip.texels() / 2);
        }
    }

    const Decimal low = Percent(10);
    ASSERT_EQ(Import({input.string(),
                      output.string(),
                      "--alpha-mask",
                      mask.string(),
                      "--alpha-cutoff",
                      low.text}),
              0);
    result = ReadLtex(output);
    EXPECT_EQ(CountCovered(result.mips[0].pixels, low.Threshold()), result.mips[0].texels());
    for (const Rgba& mip : result.mips) {
        EXPECT_EQ(CountCovered(mip.pixels, low.Threshold()), mip.texels());
    }
}

// Every refusal must be reported on stderr, return failure, and leave no output or
// preview file; an existing output is retained byte for byte.
TEST(AlphaCutoffQualification, RefusalsPrecedeEveryOutputFile) {
    struct Case {
        const char* name;
        std::vector<std::string> options;
        const char* message;
        bool missing_input;
    };
    const std::vector<Case> cases = {
        {"nan", {"--alpha-cutoff", "nan"}, "--alpha-cutoff needs a finite number in [0, 1]", false},
        {"inf", {"--alpha-cutoff", "inf"}, "--alpha-cutoff needs a finite number in [0, 1]", false},
        {"negative",
         {"--alpha-cutoff", "-0.01"},
         "--alpha-cutoff needs a finite number in [0, 1]",
         false},
        {"above one",
         {"--alpha-cutoff", "1.01"},
         "--alpha-cutoff needs a finite number in [0, 1]",
         false},
        {"trailing text",
         {"--alpha-cutoff", "0.5junk"},
         "--alpha-cutoff needs a finite number in [0, 1]",
         false},
        {"empty", {"--alpha-cutoff", ""}, "--alpha-cutoff needs a finite number in [0, 1]", false},
        {"missing value", {"--alpha-cutoff"}, "unrecognized argument '--alpha-cutoff'", false},
        {"normal map",
         {"--normal-map", "--alpha-cutoff", "0.5"},
         "Alpha coverage needs a color texture and a cutoff in [0, 1]",
         false},
        {"linear data",
         {"--linear", "--alpha-cutoff", "0.5"},
         "Alpha coverage needs a color texture and a cutoff in [0, 1]",
         false},
        {"missing color texture",
         {"--srgb", "--alpha-cutoff", "0.5"},
         "Could not load image",
         true},
    };
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    ASSERT_NO_FATAL_FAILURE(WritePng(input, NoiseImage(8, 8, 5)));
    for (const Case& refusal : cases) {
        for (const bool existing : {false, true}) {
            SCOPED_TRACE(std::string(refusal.name) + (existing ? " with existing output" : ""));
            const auto output = temp.path() / "out.ltex";
            const auto preview = temp.path() / "out.png";
            std::filesystem::remove(output);
            std::filesystem::remove(preview);
            if (existing) {
                std::ofstream(output, std::ios::binary) << "previous valid generation";
            }
            std::vector<std::string> arguments = {
                refusal.missing_input ? (temp.path() / "absent.png").string() : input.string(),
                output.string(),
                "--preview-png"};
            arguments.insert(arguments.end(), refusal.options.begin(), refusal.options.end());
            testing::internal::CaptureStderr();
            const int status = Import(arguments);
            const std::string diagnostics = testing::internal::GetCapturedStderr();
            EXPECT_NE(status, 0);
            EXPECT_NE(diagnostics.find(refusal.message), std::string::npos) << diagnostics;
            EXPECT_FALSE(std::filesystem::exists(preview));
            if (existing) {
                EXPECT_EQ(FileBytes(output), "previous valid generation");
            } else {
                EXPECT_FALSE(std::filesystem::exists(output));
            }
        }
    }
}

// An undecodable color texture and a mask that does not match it are refused before any
// output exists, even with a valid cutoff.
TEST(AlphaCutoffQualification, UndecodableAndMismatchedInputsAreRefusedWithAValidCutoff) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto corrupt = temp.path() / "corrupt.png";
    const auto mask = temp.path() / "mask.png";
    const auto output = temp.path() / "out.ltex";
    ASSERT_NO_FATAL_FAILURE(WritePng(input, NoiseImage(8, 8, 5)));
    std::ofstream(corrupt, std::ios::binary) << "this is not a png";
    const std::vector<uint8_t> small_mask(16, 255);
    ASSERT_NE(stbi_write_png(mask.string().c_str(), 4, 4, 1, small_mask.data(), 4), 0);

    testing::internal::CaptureStderr();
    EXPECT_NE(Import({corrupt.string(), output.string(), "--srgb", "--alpha-cutoff", "0.5"}), 0);
    EXPECT_NE(testing::internal::GetCapturedStderr().find("Could not load image"),
              std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(output));

    testing::internal::CaptureStderr();
    EXPECT_NE(Import({input.string(),
                      output.string(),
                      "--alpha-mask",
                      mask.string(),
                      "--alpha-cutoff",
                      "0.5"}),
              0);
    EXPECT_NE(
        testing::internal::GetCapturedStderr().find("Alpha mask must match the albedo dimensions"),
        std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(output));
}

// The worker entry point validates independently of the argument parser.
TEST(AlphaCutoffQualification, WorkerRefusesNonFiniteAndOutOfRangeCutoffs) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto output = temp.path() / "out.ltex";
    ASSERT_NO_FATAL_FAILURE(WritePng(input, NoiseImage(8, 8, 5)));
    for (const float cutoff : {std::numeric_limits<float>::quiet_NaN(),
                               std::numeric_limits<float>::infinity(),
                               -std::numeric_limits<float>::infinity(),
                               1.0001f,
                               2.0f}) {
        SCOPED_TRACE(cutoff);
        testing::internal::CaptureStderr();
        EXPECT_FALSE(process_material_texture_with_cutoff(
            input.string(), output.string(), 0, false, false, {}, true, false, cutoff));
        EXPECT_NE(
            testing::internal::GetCapturedStderr().find("Alpha coverage needs a color texture"),
            std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(output));
    }
    testing::internal::CaptureStderr();
    EXPECT_FALSE(process_material_texture_with_cutoff(
        input.string(), output.string(), 0, false, true, {}, false, false, 0.5f));
    EXPECT_NE(testing::internal::GetCapturedStderr().find("Alpha coverage needs a color texture"),
              std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(output));
    // A negative sentinel means "no coverage requested": the legacy conversion.
    ASSERT_TRUE(process_material_texture_with_cutoff(
        input.string(), output.string(), 0, false, false, {}, false, false, -1.0f));
    const auto legacy = FileBytes(output);
    ASSERT_EQ(Import({input.string(), output.string()}), 0);
    EXPECT_EQ(FileBytes(output), legacy);
}

// Repeating a conversion, and converting other things in between, gives identical bytes.
// The digests pin the complete files so any arithmetic drift on any platform shows up.
TEST(AlphaCutoffQualification, CutoffConversionsAreByteRepeatableAndLegacyBytesStayPinned) {
    TempDirectory temp;
    const auto input = temp.path() / "source.png";
    const auto first = temp.path() / "first.ltex";
    const auto second = temp.path() / "second.ltex";
    ASSERT_NO_FATAL_FAILURE(WritePng(input, NoiseImage(24, 20, 11)));

    struct Pin {
        const char* label;
        std::vector<std::string> options;
        size_t size;
        uint64_t digest;
    };
    const std::vector<Pin> pins = {
        {"legacy", {}, 2565, 8290127663696440772ull},
        {"srgb", {"--srgb"}, 2565, 9809511712512076718ull},
        {"cutoff 0.25", {"--srgb", "--alpha-cutoff", "0.25"}, 2565, 11649441731480837421ull},
        {"cutoff 0.5", {"--srgb", "--alpha-cutoff", "0.5"}, 2565, 7914497152379362771ull},
        // The cutoff alone selects material filtering, even without an explicit --srgb.
        {"cutoff 0.75", {"--alpha-cutoff", "0.75"}, 2565, 7252907751324038706ull},
    };
    for (const Pin& pin : pins) {
        SCOPED_TRACE(pin.label);
        std::vector<std::string> arguments = {input.string(), first.string()};
        arguments.insert(arguments.end(), pin.options.begin(), pin.options.end());
        ASSERT_EQ(Import(arguments), 0);
        const std::string bytes = FileBytes(first);
        EXPECT_EQ(bytes.size(), pin.size);
        EXPECT_EQ(Fnv1a(bytes), pin.digest);
        // Other conversions in between must not leak state into a repeat.
        ASSERT_EQ(Import({input.string(), second.string(), "--srgb", "--alpha-cutoff", "0.9"}), 0);
        ASSERT_EQ(Import({input.string(), second.string(), "--normal-map"}), 0);
        arguments[1] = second.string();
        ASSERT_EQ(Import(arguments), 0);
        EXPECT_EQ(FileBytes(second), bytes);
    }
}
