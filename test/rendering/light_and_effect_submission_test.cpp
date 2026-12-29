#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace {
using namespace Luminumbra::Rendering;
using Kind = LightAndEffectKind;
using Reason = RejectionReason;
using Queue = LightAndEffectSubmissionQueue;

TEST(LightAndEffectSubmission, AllKindsRetainIdentityAndInputOrder) {
    Queue queue;
    const auto submit = queue.for_mod(17);
    constexpr auto kinds = std::to_array({Kind::Point,
                                          Kind::Spot,
                                          Kind::Area,
                                          Kind::VolumetricFog,
                                          Kind::Decal,
                                          Kind::Particle,
                                          Kind::ScreenEffect});
    for (auto kind : kinds) {
        const LightAndEffectRequest request{.kind = kind, .source_id = 73, .intensity = 1.5f};
        ASSERT_EQ(submit(request), Reason::None);
        ASSERT_FALSE(queue.accepted().empty());
        EXPECT_EQ(queue.accepted().back().mod_id, 17u);
        EXPECT_EQ(queue.accepted().back().request, request);
    }
    ASSERT_EQ(queue.accepted().size(), kinds.size());
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        EXPECT_EQ(queue.accepted()[i].request.kind, kinds[i]);
    }
    EXPECT_EQ(queue.rejected(), 0u);
}

void CheckBudget(const SubmissionBudget& budget, Reason mod_limit, Reason frame_limit) {
    const LightAndEffectRequest request{.kind = Kind::Spot, .radius_m = 3.0f, .casts_shadow = true};
    Queue mod_queue(LightAndEffectLimits{.per_mod = budget});
    const auto first = mod_queue.for_mod(1);
    ASSERT_EQ(first(request), Reason::None);
    const auto saved = mod_queue.accepted().front();
    EXPECT_EQ(first(request), mod_limit);
    EXPECT_EQ(first(request), mod_limit);
    EXPECT_EQ(mod_queue.rejections(mod_limit), 2u);
    EXPECT_EQ(mod_queue.for_mod(2)(request), Reason::None);
    ASSERT_EQ(mod_queue.accepted().size(), 2u);
    EXPECT_EQ(mod_queue.accepted().front(), saved);
    Queue frame_queue(LightAndEffectLimits{.frame = budget});
    ASSERT_EQ(frame_queue.for_mod(1)(request), Reason::None);
    EXPECT_EQ(frame_queue.for_mod(2)(request), frame_limit);
    EXPECT_EQ(frame_queue.rejections(frame_limit), 1u);
    ASSERT_EQ(frame_queue.accepted().size(), 1u);
    EXPECT_EQ(frame_queue.accepted().front(), saved);
    frame_queue.reset_frame();
    EXPECT_TRUE(frame_queue.accepted().empty());
    EXPECT_EQ(frame_queue.rejected(), 0u);
    EXPECT_EQ(frame_queue.rejections(frame_limit), 0u);
    EXPECT_EQ(frame_queue.for_mod(1)(request), Reason::None);
}

TEST(LightAndEffectSubmission, EveryBudgetIsInclusiveAndIsolated) {
    CheckBudget({.count = 1}, Reason::ModCount, Reason::FrameCount);
    CheckBudget({.radius_m = 3.0}, Reason::ModRadius, Reason::FrameRadius);
    CheckBudget({.shadow_casters = 1}, Reason::ModShadows, Reason::FrameShadows);
    CheckBudget({.bytes = sizeof(AcceptedLightAndEffect)}, Reason::ModMemory, Reason::FrameMemory);
}

TEST(LightAndEffectSubmission, InvalidAndDisallowedRequestsConsumeNoBudget) {
    LightAndEffectLimits limits;
    limits.frame.count = 1;
    limits.disabled[static_cast<std::size_t>(Kind::ScreenEffect)] = true;
    Queue queue(limits);
    const auto submit = queue.for_mod(8);
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr float inf = std::numeric_limits<float>::infinity();
    for (float invalid : std::to_array({nan, inf, -inf, -1.0f})) {
        EXPECT_EQ(submit({.radius_m = invalid}), Reason::InvalidRadius);
        EXPECT_EQ(submit({.intensity = invalid}), Reason::InvalidIntensity);
    }
    EXPECT_EQ(submit({.position = {1.0f, nan, 0.0f}}), Reason::InvalidGeometry);
    EXPECT_EQ(submit({.kind = Kind::Spot, .direction = {}}), Reason::InvalidGeometry);
    EXPECT_EQ(submit({.color = {1.0f, inf, 0.0f}}), Reason::InvalidColor);
    EXPECT_EQ(submit({.kind = Kind::VolumetricFog, .casts_shadow = true}),
              Reason::UnsupportedShadow);
    EXPECT_EQ(submit({.kind = Kind::ScreenEffect}), Reason::Disallowed);
    EXPECT_EQ(submit({.kind = static_cast<Kind>(255)}), Reason::UnsupportedKind);
    EXPECT_EQ(queue.rejections(Reason::InvalidRadius), 4u);
    EXPECT_EQ(queue.rejections(Reason::InvalidIntensity), 4u);
    EXPECT_EQ(queue.rejected(), 14u);
    EXPECT_TRUE(queue.accepted().empty());
    EXPECT_EQ(submit({.kind = Kind::Decal}), Reason::None);
    EXPECT_EQ(submit({.kind = Kind::Particle}), Reason::FrameCount);
}

TEST(LightAndEffectSubmission, MemoryChargesCannotWrapOrBeUnderstated) {
    LightAndEffectLimits limits;
    limits.extra_bytes[static_cast<std::size_t>(Kind::Particle)] =
        std::numeric_limits<std::size_t>::max();
    Queue queue(limits);
    EXPECT_EQ(queue.for_mod(7)({.kind = Kind::Particle}), Reason::FrameMemory);
    EXPECT_TRUE(queue.accepted().empty());
    EXPECT_EQ(queue.for_mod(7)({}), Reason::None);
}

TEST(LightAndEffectSubmission, HardCapacitySurvivesLargeHostBudgets) {
    LightAndEffectLimits limits;
    limits.frame.count = Queue::kCapacity + 1;
    limits.per_mod = limits.frame;
    Queue queue(limits);
    for (std::size_t i = 0; i < Queue::kCapacity; ++i) {
        ASSERT_EQ(queue.for_mod(static_cast<std::uint32_t>(i))({}), Reason::None);
    }
    EXPECT_EQ(queue.for_mod(0)({}), Reason::FrameCount);
    EXPECT_EQ(queue.accepted().size(), Queue::kCapacity);
    EXPECT_EQ(queue.rejections(Reason::FrameCount), 1u);
}
} // namespace
