#include "luminumbra_client/rendering/MotionVectors.h"
#include "luminumbra_client/rendering/RenderHistory.h"
#include "luminumbra_common/core/Environment.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <optional>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::Rendering::Motion;
using nlohmann::json;

json Schema() {
    return json::parse(
        std::ifstream(LUMINUMBRA_SOURCE_ROOT "/docs/schemas/motion-vectors.v1.schema.json"));
}

// The v1 schema has one legal descriptor. JSON Schema's object const closes
// every nested field, including omissions and additional properties.
bool ValidDescriptor(const json& schema, const json& descriptor) {
    return schema.at("$schema") == "https://json-schema.org/draft/2020-12/schema" &&
           schema.at("type") == "object" && descriptor.is_object() &&
           schema.at("const") == descriptor;
}

TEST(MotionVectors, SchemaRequiresTheCompleteWrapperDescriptor) {
    const auto schema = Schema();
    const json descriptor = {
        {"schema", "luminumbra.motion_vectors.v1"},
        {"format", "RG16F"},
        {"extent", "render"},
        {"units", "pixels"},
        {"origin", "top_left"},
        {"axes", {"right", "down"}},
        {"pixel_center", {0.5, 0.5}},
        {"direction", "previous_minus_current"},
        {"jitter",
         {{"in_vectors", false},
          {"sequence", "halton"},
          {"bases", {2, 3}},
          {"period", kJitterPeriod},
          {"first_index", 1},
          {"offset_px", {-0.5, -0.5}},
          {"disabled_px", {0, 0}}}},
        {"depth",
         {{"space", "device"}, {"reversed_z", true}, {"near", 1}, {"far", 0}, {"clear", 0}}},
        {"exposure",
         {{"format", "R32F"},
          {"extent", {1, 1}},
          {"operation", "multiply_linear_hdr"},
          {"neutral", 1}}},
        {"masks",
         {{"format", "R8_UNORM"},
          {"extent", "render"},
          {"reactive", {"stable", "reject_history"}},
          {"transparency_composition", {"opaque", "fully_composited"}},
          {"disocclusion", {"correspondence", "reject_history"}}}}};
    ASSERT_TRUE(ValidDescriptor(schema, descriptor));
    if (const auto root = Luminumbra::Core::ReadEnvironment("LUMINUMBRA_MOTION_CAPTURE")) {
        std::ofstream stream(std::filesystem::path(*root) / "inputs.json");
        stream << descriptor << '\n';
        stream.close();
        ASSERT_TRUE(stream.good());
    }
    auto wrong = descriptor;
    wrong["jitter"]["in_vectors"] = true;
    EXPECT_FALSE(ValidDescriptor(schema, wrong));
    wrong = descriptor;
    wrong["direction"] = "current_minus_previous";
    EXPECT_FALSE(ValidDescriptor(schema, wrong));
    wrong = descriptor;
    wrong.erase("exposure");
    EXPECT_FALSE(ValidDescriptor(schema, wrong));
    wrong = descriptor;
    wrong["units"] = "uv";
    EXPECT_FALSE(ValidDescriptor(schema, wrong));
}

TEST(MotionVectors, HandComputedPixelsAndSign) {
    EXPECT_EQ(NdcDeltaToPixels({0.25, 0.5}, {128, 64}), glm::dvec2(16, -16));
    // Unjittered current (34, 17), previous (30, 20).
    const auto motion =
        VectorPixels({{34.25, 16.75}, {0.25, -0.25}}, {{29.5, 20.125}, {-0.5, 0.125}});
    EXPECT_EQ(motion, glm::vec2(-4, 3));
    // 1 + 1/4096 rounds to 1 in binary16.
    EXPECT_EQ(VectorPixels({{0, 0}, {0, 0}}, {{1 + 1.0 / 4096, 0}, {0, 0}}), glm::vec2(1, 0));
    EXPECT_EQ(PreviousUv({34.0 / 128, 17.0 / 64}, motion, {128, 64}),
              glm::dvec2(30.0 / 128, 20.0 / 64));
}

TEST(MotionVectors, StationaryIsExactlyZeroAcrossJitterWrap) {
    EXPECT_DOUBLE_EQ(JitterPixels(0).x, 0.0);
    EXPECT_DOUBLE_EQ(JitterPixels(0).y, -1.0 / 6);
    EXPECT_DOUBLE_EQ(JitterPixels(1).x, -0.25);
    EXPECT_DOUBLE_EQ(JitterPixels(1).y, 1.0 / 6);
    EXPECT_EQ(JitterPixels(16), JitterPixels(0));
    for (const auto point : {glm::dvec2(18.5, 9.5), glm::dvec2(0.2, 1.0 / 3)}) {
        for (unsigned i = 1; i <= kJitterPeriod; ++i) {
            const auto a = JitterPixels(i - 1);
            const auto b = JitterPixels(i);
            EXPECT_EQ(VectorPixels({point + b, b}, {point + a, a}), glm::vec2(0));
        }
    }
}

// Simulate a reconstruction wrapper accepting a render-resolution pixel field.
std::optional<glm::dvec2> Wrapper(const json& contract,
                                  const RenderHistory& history,
                                  glm::dvec2 uv,
                                  glm::dvec2 vector_px,
                                  glm::dvec2 size) {
    const auto color = history.read(HistoryResource::Color);
    if (!color || color != history.read(HistoryResource::Depth) ||
        contract.at("units") != "pixels" || contract.at("direction") != "previous_minus_current" ||
        contract.at("jitter").at("in_vectors") != false ||
        contract.at("depth").at("reversed_z") != true) {
        return std::nullopt;
    }
    const auto previous = PreviousUv(uv, vector_px, size);
    if (previous.x < 0 || previous.x >= 1 || previous.y < 0 || previous.y >= 1) {
        return std::nullopt;
    }
    return previous;
}

TEST(MotionVectors, ReconstructionWrapperConsumesSchemaAndRejectsInvalidHistory) {
    const auto contract = Schema().at("const");
    RenderHistory history(1);
    const auto sample = [&] {
        return Wrapper(contract, history, {0.5, 0.5}, {-4, 3}, {32, 16});
    };
    EXPECT_FALSE(sample());
    HistoryWrites writes;
    writes.set(static_cast<std::size_t>(HistoryResource::Color));
    ASSERT_TRUE(history.publish(history.next_write(), writes));
    EXPECT_FALSE(sample());
    ASSERT_TRUE(history.publish(history.next_write(), ResolveWrites()));
    EXPECT_EQ(sample(), glm::dvec2(0.375, 0.6875));
    EXPECT_FALSE(Wrapper(contract, history, {0, 0}, {-4, 3}, {32, 16}));
    history.reset(HistoryReset::Resize);
    EXPECT_FALSE(sample());
}
} // namespace
