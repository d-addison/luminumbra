#include "luminumbra_client/rendering/MotionFixtures.h"
#include "motion_capture.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

#include <glm/packing.hpp>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Motion;

// FNV-1a over explicit little-endian words. Never hash native structs or padding.
std::string Fingerprint(const Script& script) {
    std::uint64_t hash = 14695981039346656037ULL;
    const auto word = [&hash](std::uint32_t value) {
        for (int i = 0; i < 4; ++i) {
            hash ^= value & 255u;
            hash *= 1099511628211ULL;
            value >>= 8;
        }
    };
    const auto frames = Rasterize(script);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        word(static_cast<unsigned>(frame.size.x));
        word(static_cast<unsigned>(frame.size.y));
        word(static_cast<unsigned>(script[i].output_size.x));
        word(static_cast<unsigned>(script[i].output_size.y));
        word(frame.reset ? static_cast<unsigned>(*frame.reset) + 1u : 0u);
        for (const auto& pixel : frame.pixels) {
            word(static_cast<unsigned>(pixel.luma));
            word(static_cast<unsigned>(pixel.depth));
            word(glm::packHalf2x16(pixel.motion));
            word(static_cast<unsigned>(pixel.reactive));
            word(static_cast<unsigned>(pixel.composition));
            word(pixel.disoccluded ? 1u : 0u);
        }
    }
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(16) << hash;
    return out.str();
}

// FNV-1a over the clean luma bytes of one reference plane, as saved for replay.
std::string PlaneHash(const ReferenceFrame& frame) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto& pixel : frame.pixels) {
        hash ^= static_cast<std::uint8_t>(pixel.luma);
        hash *= 1099511628211ULL;
    }
    std::ostringstream out;
    out << std::hex << std::setfill('0') << std::setw(16) << hash;
    return out.str();
}

// The replay of a capture compares every saved reference plane with these, so an image
// substituted for a plane, repeated or exchanged between frames cannot qualify.
void PrintPlanes(std::string_view name, const Script& script) {
    const auto frames = Rasterize(script);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        std::cout << "motion_plane " << name << ' ' << i << ' ' << frames[i].size.x << ' '
                  << frames[i].size.y << ' ' << PlaneHash(frames[i]) << '\n';
    }
}

TEST(MotionFixtures, RepeatedGenerationMatchesCommittedReference) {
    const auto manifest = nlohmann::json::parse(
        std::ifstream(LUMINUMBRA_SOURCE_ROOT "/test/rendering/fixtures/motion_reference.json"));
    const auto& records = manifest.at("fixtures");
    EXPECT_EQ(records.size(), kFixtures.size());
    for (const auto fixture : kFixtures) {
        const auto hash = Fingerprint(MakeScript(fixture));
        EXPECT_EQ(hash, Fingerprint(MakeScript(fixture)));
        EXPECT_EQ(hash, records.at(fixture.name).at("fnv1a64").get<std::string>())
            << fixture.name << " " << hash;
    }
    if (Luminumbra::Core::ReadEnvironment("LUMINUMBRA_MOTION_CAPTURE")) {
        for (const auto fixture : kFixtures) {
            PrintPlanes(fixture.name, MakeScript(fixture));
        }
        PrintPlanes(kWorldChange.name, MakeWorldChangeScript());
    }
}

const Pixel& At(const ReferenceFrame& frame, int x, int y) {
    return frame.pixels.at(frame.index({x, y}));
}

void ExpectMotion(const Pixel& pixel, float x, float y) {
    if (x == 0 && y == 0) {
        EXPECT_EQ(pixel.motion, glm::vec2(0));
    } else {
        EXPECT_NEAR(pixel.motion.x, x, 1.0f / 16);
        EXPECT_NEAR(pixel.motion.y, y, 1.0f / 16);
    }
}

TEST(MotionFixtures, RigidAndStationaryAnalyticTracks) {
    const auto frames = Rasterize(MakeScript({"quads", Scene::Quads}));
    constexpr int origins[]{3, 5, 8, 12, 15, 17, 18};
    constexpr float backwards[]{0, -2, -3, -4, -3, -2, -1};
    for (std::size_t i = 1; i < frames.size(); ++i) {
        for (int x = 0; x < 12; ++x) {
            ExpectMotion(At(frames[i], origins[i] + x, 5), backwards[i], 0);
        }
        const auto other = static_cast<int>(std::round(28 - 1.25 * static_cast<double>(i)));
        ExpectMotion(At(frames[i], other, 16), 1.25f, 0);
        ExpectMotion(At(frames[i], 0, 0), 0, 0);
    }
}

TEST(MotionFixtures, SingleRowQuadKeepsItsRigidMotion) {
    auto script = MakeScript({"quads", Scene::Quads});
    for (auto& frame : script) {
        frame.layers.front().size.y = 1;
    }
    const auto frames = Rasterize(script);
    ExpectMotion(At(frames[1], 5, 4), -2, 0);
    EXPECT_EQ(At(frames[1], 5, 5).depth, 0);
}

TEST(MotionFixtures, OpposingBonePaletteAndCadence) {
    const auto run = Rasterize(MakeScript({"run_cycle", Scene::RunCycle}));
    const auto gait = Rasterize(MakeScript({"gait", Scene::Gait}));
    // Local (1,4) starts at (11,14) and (23,14). The root travels +1
    // while the two limbs rotate a quarter turn in opposite directions.
    ExpectMotion(At(run[1], 7, 11), 4, 3);
    ExpectMotion(At(run[1], 27, 9), -4, 5);
    ExpectMotion(At(gait[1], 12, 14), -1, 0);
    ExpectMotion(At(gait[2], 8, 11), 4, 3);
    ExpectMotion(At(gait[2], 28, 9), -4, 5);
}

TEST(MotionFixtures, OcclusionSwayScrollBurstAndTransmission) {
    const auto wall = Rasterize(MakeScript({"occluder", Scene::Occluder}));
    EXPECT_GT(At(wall[0], 9, 8).depth, At(wall[1], 9, 8).depth);
    EXPECT_TRUE(At(wall[1], 9, 8).disoccluded);
    ExpectMotion(At(wall[1], 9, 8), 0, 0);
    ExpectMotion(At(wall[1], 11, 8), -2, 0);
    const auto plant = Rasterize(MakeScript({"foliage", Scene::Foliage}));
    ExpectMotion(At(plant[1], 21, 4), -3, 0);
    ExpectMotion(At(plant[1], 18, 19), 0, 0);
    const auto water = Rasterize(MakeScript({"water", Scene::Water}));
    ExpectMotion(At(water[1], 8, 10), -2, 0);
    EXPECT_EQ(At(water[1], 8, 10).luma, At(water[0], 6, 10).luma);
    EXPECT_TRUE(At(water[1], 0, 10).disoccluded);
    const auto burst = Rasterize(MakeScript({"particles", Scene::Particles}));
    for (int dx : {-2, 2}) {
        for (int dy : {-1, 1}) {
            const auto& particle = At(burst[1], 19 + dx, 11 + dy);
            ExpectMotion(particle, static_cast<float>(-dx), static_cast<float>(-dy));
            EXPECT_EQ(particle.reactive, 255);
        }
    }
    const auto glass = Rasterize(MakeScript({"glass", Scene::Glass}));
    const auto& through = At(glass[1], 11, 9);
    ExpectMotion(through, -2, 0);
    EXPECT_EQ(through.luma, (224 + 96) / 2);
    EXPECT_EQ(through.composition, 128);
    ExpectMotion(At(glass[1], 20, 9), 0, 0);
}

TEST(MotionFixtures, ResetHasNoCorrespondenceAndNextFrameUsesNewGeometry) {
    for (const auto fixture : kFixtures) {
        if (!fixture.reset) {
            continue;
        }
        SCOPED_TRACE(fixture.name);
        const auto script = MakeScript(fixture);
        const auto frames = Rasterize(script);
        const auto& cut = frames[kResetFrame];
        EXPECT_EQ(cut.reset, fixture.reset);
        for (const auto& pixel : cut.pixels) {
            EXPECT_TRUE(pixel.disoccluded);
            ExpectMotion(pixel, 0, 0);
        }
        const int x = fixture.reset == HistoryReset::CameraCut  ? 14
                      : fixture.reset == HistoryReset::Teleport ? 20
                                                                : 8;
        EXPECT_EQ(At(cut, x, 7).depth, 192);
        const auto& next = At(frames[kResetFrame + 1], x + 1, 7);
        ExpectMotion(next, -1, 0);
        EXPECT_FALSE(next.disoccluded);
        if (fixture.reset == HistoryReset::Resize) {
            EXPECT_EQ(cut.size, glm::ivec2(48, 28));
            EXPECT_EQ(script[kResetFrame].output_size, cut.size);
        }
        if (fixture.reset == HistoryReset::RenderScaleChange) {
            EXPECT_EQ(cut.size, glm::ivec2(30, 18));
            EXPECT_EQ(script[kResetFrame].output_size, glm::ivec2(40, 24));
        }
    }
}
} // namespace
