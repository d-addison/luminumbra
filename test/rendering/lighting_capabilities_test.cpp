// GL-free hardware capability and lighting tier resolution tests.
#include "luminumbra_client/rendering/LightingCapabilities.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

using namespace Luminumbra::Rendering;

HardwareCapabilities MakeGtx1060Floor() {
    return HardwareCapabilities{
        .vendor = GpuVendor::Nvidia,
        .vram_mib = 6144u,
        .has_acceleration_structures = false,
        .has_inline_ray_query = false,
        .has_ray_pipelines = false,
        .supports_compute = true,
        .driver_rt_blocklisted = false,
    };
}

HardwareCapabilities MakeRx580Floor() {
    return HardwareCapabilities{
        .vendor = GpuVendor::Amd,
        .vram_mib = 8192u,
        .has_acceleration_structures = false,
        .has_inline_ray_query = false,
        .has_ray_pipelines = false,
        .supports_compute = true,
        .driver_rt_blocklisted = false,
    };
}

HardwareCapabilities MakeLowVram4GiB() {
    return HardwareCapabilities{
        .vendor = GpuVendor::Intel,
        .vram_mib = 4096u,
        .has_acceleration_structures = false,
        .has_inline_ray_query = false,
        .has_ray_pipelines = false,
        .supports_compute = true,
        .driver_rt_blocklisted = false,
    };
}

HardwareCapabilities
MakeRtCapableGpu(std::uint32_t vram_mib, bool inline_query = true, bool ray_pipelines = true) {
    return HardwareCapabilities{
        .vendor = GpuVendor::Nvidia,
        .vram_mib = vram_mib,
        .has_acceleration_structures = true,
        .has_inline_ray_query = inline_query,
        .has_ray_pipelines = ray_pipelines,
        .supports_compute = true,
        .driver_rt_blocklisted = false,
    };
}

void ExpectAllHighNonRtFeaturesActive(const LightingTierPlan& plan) {
    EXPECT_TRUE(plan.cascaded_shadows.requested);
    EXPECT_TRUE(plan.cascaded_shadows.effective);
    EXPECT_EQ(plan.cascaded_shadows.refusal_code, LightingRefusalCode::None);
    EXPECT_TRUE(plan.cascaded_shadows.refusal_reason.empty());

    EXPECT_TRUE(plan.screen_space_ao.requested);
    EXPECT_TRUE(plan.screen_space_ao.effective);
    EXPECT_EQ(plan.screen_space_ao.refusal_code, LightingRefusalCode::None);
    EXPECT_TRUE(plan.screen_space_ao.refusal_reason.empty());

    EXPECT_TRUE(plan.screen_space_reflections.requested);
    EXPECT_TRUE(plan.screen_space_reflections.effective);
    EXPECT_EQ(plan.screen_space_reflections.refusal_code, LightingRefusalCode::None);
    EXPECT_TRUE(plan.screen_space_reflections.refusal_reason.empty());

    EXPECT_TRUE(plan.volumetric_lighting.requested);
    EXPECT_TRUE(plan.volumetric_lighting.effective);
    EXPECT_EQ(plan.volumetric_lighting.refusal_code, LightingRefusalCode::None);
    EXPECT_TRUE(plan.volumetric_lighting.refusal_reason.empty());
}

void ExpectEveryRtEffectDisabledWithSubstring(const LightingTierPlan& plan,
                                              LightingRefusalCode expected_code,
                                              std::string_view expected_token) {
    const std::array<const RtEffectStatus*, 3> effects{
        &plan.rt_shadows,
        &plan.rt_reflections,
        &plan.rt_global_illumination,
    };
    for (const RtEffectStatus* effect : effects) {
        EXPECT_FALSE(effect->effective);
        EXPECT_EQ(effect->refusal_code, expected_code);
        EXPECT_FALSE(effect->refusal_reason.empty());
        EXPECT_NE(effect->refusal_reason.find(expected_token), std::string::npos)
            << "refusal_reason=" << effect->refusal_reason;
    }
}

TEST(LightingCapabilities, VramClassBoundariesMatchContract) {
    EXPECT_EQ(ClassifyVram(0u), VramClass::Low);
    EXPECT_EQ(ClassifyVram(2048u), VramClass::Low);
    EXPECT_EQ(ClassifyVram(4096u), VramClass::Low);
    EXPECT_EQ(ClassifyVram(6143u), VramClass::Low);
    EXPECT_EQ(ClassifyVram(6144u), VramClass::Floor6GiB);
    EXPECT_EQ(ClassifyVram(8191u), VramClass::Floor6GiB);
    EXPECT_EQ(ClassifyVram(8192u), VramClass::Mid8GiB);
    EXPECT_EQ(ClassifyVram(12287u), VramClass::Mid8GiB);
    EXPECT_EQ(ClassifyVram(12288u), VramClass::High12GiBPlus);
    EXPECT_EQ(ClassifyVram(24576u), VramClass::High12GiBPlus);

    EXPECT_EQ(GpuVendorName(GpuVendor::Nvidia), "nvidia");
    EXPECT_EQ(GpuVendorName(GpuVendor::Amd), "amd");
    EXPECT_EQ(GpuVendorName(GpuVendor::Intel), "intel");
    EXPECT_EQ(GpuVendorName(GpuVendor::Software), "software");
    EXPECT_EQ(GpuVendorName(GpuVendor::Unknown), "unknown");
    EXPECT_EQ(LightingTierName(LightingTier::Low), "low");
    EXPECT_EQ(LightingTierName(LightingTier::High), "high");
    EXPECT_EQ(LightingTierName(LightingTier::UltraRt), "ultra_rt");
    EXPECT_EQ(VramClassName(VramClass::Floor6GiB), "floor_6gib");
}

TEST(LightingCapabilities, FloorGpuGtx1060RunsHighNonRtAndRefusesRtExplicitly) {
    const HardwareCapabilities gtx1060 = MakeGtx1060Floor();
    EXPECT_EQ(gtx1060.vram_class(), VramClass::Floor6GiB);
    EXPECT_EQ(RecommendLightingTier(gtx1060), LightingTier::High);

    const LightingTierPlan auto_plan = ResolveAutoLightingTier(gtx1060);
    EXPECT_EQ(auto_plan.requested_tier, LightingTier::High);
    EXPECT_EQ(auto_plan.effective_tier, LightingTier::High);
    EXPECT_FALSE(auto_plan.downgraded);
    EXPECT_TRUE(auto_plan.downgrade_reason.empty());
    ExpectAllHighNonRtFeaturesActive(auto_plan);
    EXPECT_FALSE(auto_plan.any_rt_effective());
    ExpectEveryRtEffectDisabledWithSubstring(auto_plan,
                                             LightingRefusalCode::MissingAccelerationStructures,
                                             "missing_acceleration_structures");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(auto_plan));

    const LightingTierPlan ultra_request = ResolveLightingTier(gtx1060, LightingTier::UltraRt);
    EXPECT_EQ(ultra_request.effective_tier, LightingTier::High);
    EXPECT_TRUE(ultra_request.downgraded);
    EXPECT_FALSE(ultra_request.downgrade_reason.empty());
    EXPECT_TRUE(ultra_request.rt_shadows.requested);
    EXPECT_TRUE(ultra_request.rt_reflections.requested);
    EXPECT_TRUE(ultra_request.rt_global_illumination.requested);
    ExpectAllHighNonRtFeaturesActive(ultra_request);
    ExpectEveryRtEffectDisabledWithSubstring(ultra_request,
                                             LightingRefusalCode::MissingAccelerationStructures,
                                             "insufficient_vram_for_rt");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(ultra_request));
}

TEST(LightingCapabilities, FloorGpuRx580AndMidNonRtMapToHighWithExplicitRtRefusal) {
    const HardwareCapabilities rx580 = MakeRx580Floor();
    EXPECT_EQ(rx580.vram_class(), VramClass::Mid8GiB);
    EXPECT_EQ(RecommendLightingTier(rx580), LightingTier::High);

    const LightingTierPlan plan = ResolveLightingTier(rx580, LightingTier::UltraRt);
    EXPECT_EQ(plan.effective_tier, LightingTier::High);
    EXPECT_TRUE(plan.downgraded);
    EXPECT_NE(plan.downgrade_reason.find("missing_acceleration_structures"), std::string::npos);
    EXPECT_EQ(plan.downgrade_reason.find("insufficient_vram_for_rt"), std::string::npos);
    ExpectAllHighNonRtFeaturesActive(plan);
    ExpectEveryRtEffectDisabledWithSubstring(
        plan, LightingRefusalCode::MissingAccelerationStructures, "missing_ray_execution");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilities, LowVramFloorMapsToLowWithExplicitRefusals) {
    const HardwareCapabilities gpu4gb = MakeLowVram4GiB();
    EXPECT_EQ(gpu4gb.vram_class(), VramClass::Low);
    EXPECT_EQ(RecommendLightingTier(gpu4gb), LightingTier::Low);

    const LightingTierPlan auto_plan = ResolveAutoLightingTier(gpu4gb);
    EXPECT_EQ(auto_plan.requested_tier, LightingTier::Low);
    EXPECT_EQ(auto_plan.effective_tier, LightingTier::Low);
    EXPECT_FALSE(auto_plan.downgraded);
    EXPECT_TRUE(auto_plan.cascaded_shadows.effective);
    EXPECT_TRUE(auto_plan.screen_space_ao.effective);
    EXPECT_FALSE(auto_plan.screen_space_reflections.effective);
    EXPECT_FALSE(auto_plan.volumetric_lighting.effective);
    ExpectEveryRtEffectDisabledWithSubstring(auto_plan,
                                             LightingRefusalCode::MissingAccelerationStructures,
                                             "missing_acceleration_structures");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(auto_plan));

    const LightingTierPlan high_request = ResolveLightingTier(gpu4gb, LightingTier::High);
    EXPECT_EQ(high_request.effective_tier, LightingTier::Low);
    EXPECT_TRUE(high_request.downgraded);
    EXPECT_NE(high_request.downgrade_reason.find("insufficient_vram_for_high_tier"),
              std::string::npos);
    EXPECT_TRUE(high_request.screen_space_reflections.requested);
    EXPECT_FALSE(high_request.screen_space_reflections.effective);
    EXPECT_EQ(high_request.screen_space_reflections.refusal_code,
              LightingRefusalCode::InsufficientVramForHighTier);
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(high_request));

    const LightingTierPlan ultra_request = ResolveLightingTier(gpu4gb, LightingTier::UltraRt);
    EXPECT_EQ(ultra_request.effective_tier, LightingTier::Low);
    EXPECT_TRUE(ultra_request.downgraded);
    EXPECT_NE(ultra_request.downgrade_reason.find("insufficient_vram_for_rt"), std::string::npos);
    EXPECT_NE(ultra_request.downgrade_reason.find("insufficient_vram_for_high_tier"),
              std::string::npos);
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(ultra_request));
}

TEST(LightingCapabilities, RtCapable8GiBPlusMapsToUltraRtWithEmptyRefusalReasons) {
    const std::array<HardwareCapabilities, 3> rt_gpus{
        MakeRtCapableGpu(8192u, true, false),
        MakeRtCapableGpu(12288u, false, true),
        MakeRtCapableGpu(16384u, true, true),
    };

    for (const HardwareCapabilities& gpu : rt_gpus) {
        EXPECT_TRUE(IsHardwareRtEligible(gpu));
        EXPECT_EQ(RecommendLightingTier(gpu), LightingTier::UltraRt);

        const LightingTierPlan plan = ResolveAutoLightingTier(gpu);
        EXPECT_EQ(plan.requested_tier, LightingTier::UltraRt);
        EXPECT_EQ(plan.effective_tier, LightingTier::UltraRt);
        EXPECT_FALSE(plan.downgraded);
        EXPECT_TRUE(plan.downgrade_reason.empty());
        EXPECT_TRUE(plan.all_rt_effective());
        EXPECT_TRUE(plan.rt_shadows.refusal_reason.empty());
        EXPECT_TRUE(plan.rt_reflections.refusal_reason.empty());
        EXPECT_TRUE(plan.rt_global_illumination.refusal_reason.empty());
        EXPECT_EQ(plan.rt_shadows.refusal_code, LightingRefusalCode::None);
        EXPECT_EQ(plan.rt_reflections.refusal_code, LightingRefusalCode::None);
        EXPECT_EQ(plan.rt_global_illumination.refusal_code, LightingRefusalCode::None);
        ExpectAllHighNonRtFeaturesActive(plan);
        EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));

        // Explicitly requesting High or Low on an RT GPU never silently enables RT.
        const LightingTierPlan high_plan = ResolveLightingTier(gpu, LightingTier::High);
        EXPECT_EQ(high_plan.effective_tier, LightingTier::High);
        EXPECT_FALSE(high_plan.downgraded);
        EXPECT_FALSE(high_plan.any_rt_effective());
        ExpectEveryRtEffectDisabledWithSubstring(high_plan,
                                                 LightingRefusalCode::TierDoesNotRequestEffect,
                                                 "tier_does_not_request_effect");
        EXPECT_TRUE(VerifyTruthfulCapabilityReport(high_plan));
    }
}

TEST(LightingCapabilities, RtCapableLowVram6GiBDowngradesWithExplicitVramRefusal) {
    const HardwareCapabilities rt_6gb = MakeRtCapableGpu(6144u, true, true);
    EXPECT_EQ(rt_6gb.vram_class(), VramClass::Floor6GiB);
    EXPECT_FALSE(IsHardwareRtEligible(rt_6gb));
    EXPECT_EQ(RecommendLightingTier(rt_6gb), LightingTier::High);

    const LightingTierPlan plan = ResolveLightingTier(rt_6gb, LightingTier::UltraRt);
    EXPECT_EQ(plan.effective_tier, LightingTier::High);
    EXPECT_TRUE(plan.downgraded);
    EXPECT_NE(plan.downgrade_reason.find("insufficient_vram_for_rt"), std::string::npos);
    EXPECT_NE(plan.downgrade_reason.find("6144"), std::string::npos);
    EXPECT_NE(plan.downgrade_reason.find("8192"), std::string::npos);
    ExpectAllHighNonRtFeaturesActive(plan);
    EXPECT_FALSE(plan.any_rt_effective());
    ExpectEveryRtEffectDisabledWithSubstring(
        plan, LightingRefusalCode::InsufficientVramForRt, "insufficient_vram_for_rt");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilities, ForcedOffAndBlocklistedDriverDisableRtExplicitly) {
    const HardwareCapabilities rt_gpu = MakeRtCapableGpu(12288u, true, true);

    const LightingTierPlan forced_off =
        ResolveLightingTier(rt_gpu, LightingTier::UltraRt, /*force_rt_off=*/true);
    EXPECT_EQ(forced_off.effective_tier, LightingTier::High);
    EXPECT_TRUE(forced_off.downgraded);
    EXPECT_TRUE(forced_off.force_rt_off);
    EXPECT_FALSE(forced_off.any_rt_effective());
    ExpectAllHighNonRtFeaturesActive(forced_off);
    ExpectEveryRtEffectDisabledWithSubstring(
        forced_off, LightingRefusalCode::ForcedRtOff, "forced_rt_off");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(forced_off));

    HardwareCapabilities blocklisted_gpu = rt_gpu;
    blocklisted_gpu.driver_rt_blocklisted = true;
    EXPECT_FALSE(IsHardwareRtEligible(blocklisted_gpu));
    EXPECT_EQ(RecommendLightingTier(blocklisted_gpu), LightingTier::High);

    const LightingTierPlan blocklisted =
        ResolveLightingTier(blocklisted_gpu, LightingTier::UltraRt);
    EXPECT_EQ(blocklisted.effective_tier, LightingTier::High);
    EXPECT_TRUE(blocklisted.downgraded);
    EXPECT_FALSE(blocklisted.any_rt_effective());
    ExpectAllHighNonRtFeaturesActive(blocklisted);
    ExpectEveryRtEffectDisabledWithSubstring(
        blocklisted, LightingRefusalCode::DriverRtBlocklisted, "driver_rt_blocklisted");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(blocklisted));
}

TEST(LightingCapabilities, PartialRtHardwareSoftwareAndMissingComputeRefuseTruthfully) {
    const HardwareCapabilities missing_exec = MakeRtCapableGpu(12288u, false, false);
    const LightingTierPlan no_exec_plan = ResolveLightingTier(missing_exec, LightingTier::UltraRt);
    EXPECT_EQ(no_exec_plan.effective_tier, LightingTier::High);
    ExpectEveryRtEffectDisabledWithSubstring(
        no_exec_plan, LightingRefusalCode::MissingRayExecution, "missing_ray_execution");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(no_exec_plan));

    HardwareCapabilities software_rt = MakeRtCapableGpu(12288u, true, true);
    software_rt.vendor = GpuVendor::Software;
    const LightingTierPlan software_plan = ResolveLightingTier(software_rt, LightingTier::UltraRt);
    EXPECT_EQ(software_plan.effective_tier, LightingTier::High);
    ExpectEveryRtEffectDisabledWithSubstring(
        software_plan, LightingRefusalCode::SoftwareRenderer, "software_renderer");
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(software_plan));

    HardwareCapabilities no_compute = MakeGtx1060Floor();
    no_compute.supports_compute = false;
    const LightingTierPlan no_compute_plan = ResolveLightingTier(no_compute, LightingTier::High);
    EXPECT_EQ(no_compute_plan.effective_tier, LightingTier::High);
    EXPECT_TRUE(no_compute_plan.cascaded_shadows.effective);
    EXPECT_TRUE(no_compute_plan.screen_space_ao.effective);
    EXPECT_TRUE(no_compute_plan.screen_space_reflections.effective);
    EXPECT_TRUE(no_compute_plan.volumetric_lighting.requested);
    EXPECT_FALSE(no_compute_plan.volumetric_lighting.effective);
    EXPECT_EQ(no_compute_plan.volumetric_lighting.refusal_code,
              LightingRefusalCode::MissingComputeSupport);
    EXPECT_NE(no_compute_plan.volumetric_lighting.refusal_reason.find("missing_compute_support"),
              std::string::npos);
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(no_compute_plan));
}

void ExpectTruthfulForAllRequests(const HardwareCapabilities& caps) {
    const std::array<LightingTier, 3> tiers{
        LightingTier::Low,
        LightingTier::High,
        LightingTier::UltraRt,
    };
    for (const bool force_rt_off : {false, true}) {
        for (const LightingTier tier : tiers) {
            const LightingTierPlan plan = ResolveLightingTier(caps, tier, force_rt_off);
            ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));
        }
    }
}

TEST(LightingCapabilities, ExhaustiveCapabilityMatrixAlwaysProducesTruthfulPlans) {
    const std::array<GpuVendor, 5> vendors{
        GpuVendor::Nvidia,
        GpuVendor::Amd,
        GpuVendor::Intel,
        GpuVendor::Software,
        GpuVendor::Unknown,
    };
    const std::array<std::uint32_t, 5> vram_samples{0u, 4096u, 6144u, 8192u, 12288u};

    for (const GpuVendor vendor : vendors) {
        for (const std::uint32_t vram_mib : vram_samples) {
            for (std::uint32_t mask = 0u; mask < 32u; ++mask) {
                const HardwareCapabilities caps{
                    .vendor = vendor,
                    .vram_mib = vram_mib,
                    .has_acceleration_structures = (mask & 1u) != 0u,
                    .has_inline_ray_query = (mask & 2u) != 0u,
                    .has_ray_pipelines = (mask & 4u) != 0u,
                    .supports_compute = (mask & 8u) != 0u,
                    .driver_rt_blocklisted = (mask & 16u) != 0u,
                };
                ExpectTruthfulForAllRequests(caps);
            }
        }
    }
}

// Red-before / green-after negative controls: one independent test per validator guard.

TEST(LightingCapabilitiesNegativeControl, SilentRtDisablementIsRejectedThenRestored) {
    LightingTierPlan plan = ResolveLightingTier(MakeRtCapableGpu(6144u), LightingTier::UltraRt);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));

    const std::string saved_shadows = plan.rt_shadows.refusal_reason;
    plan.rt_shadows.refusal_reason.clear();
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.rt_shadows.refusal_reason = "   \t\n";
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.rt_shadows.refusal_reason = saved_shadows;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));

    const std::string saved_reflections = plan.rt_reflections.refusal_reason;
    plan.rt_reflections.refusal_reason.clear();
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.rt_reflections.refusal_reason = saved_reflections;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));

    const std::string saved_gi = plan.rt_global_illumination.refusal_reason;
    plan.rt_global_illumination.refusal_reason.clear();
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.rt_global_illumination.refusal_reason = saved_gi;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilitiesNegativeControl, SilentRtEnablementWithoutHardwareIsRejected) {
    LightingTierPlan plan = ResolveLightingTier(MakeGtx1060Floor(), LightingTier::UltraRt);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));

    const RtEffectStatus saved = plan.rt_reflections;
    plan.rt_reflections.effective = true;
    plan.rt_reflections.refusal_code = LightingRefusalCode::None;
    plan.rt_reflections.refusal_reason.clear();
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));

    plan.rt_reflections = saved;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilitiesNegativeControl, ActiveRtUnderForceOffOrBlocklistIsRejected) {
    LightingTierPlan plan = ResolveLightingTier(MakeRtCapableGpu(12288u), LightingTier::UltraRt);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));

    plan.force_rt_off = true;
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.force_rt_off = false;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));

    plan.capabilities.driver_rt_blocklisted = true;
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.capabilities.driver_rt_blocklisted = false;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilitiesNegativeControl, ActiveRtBelow8GiBVramIsRejected) {
    LightingTierPlan plan = ResolveLightingTier(MakeRtCapableGpu(8192u), LightingTier::UltraRt);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));

    plan.capabilities.vram_mib = 6144u;
    plan.vram_class = VramClass::Floor6GiB;
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));

    plan.capabilities.vram_mib = 8192u;
    plan.vram_class = VramClass::Mid8GiB;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilitiesNegativeControl, ActiveRtWithStaleRefusalReasonIsRejected) {
    LightingTierPlan plan = ResolveLightingTier(MakeRtCapableGpu(12288u), LightingTier::UltraRt);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));

    plan.rt_global_illumination.refusal_reason = "stale_reason";
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));

    plan.rt_global_illumination.refusal_reason.clear();
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilitiesNegativeControl, HardwareRefusalMaskedAsUnrequestedIsRejected) {
    LightingTierPlan plan = ResolveLightingTier(MakeGtx1060Floor(), LightingTier::High);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));

    const LightingRefusalCode saved_code = plan.rt_shadows.refusal_code;
    plan.rt_shadows.refusal_code = LightingRefusalCode::TierDoesNotRequestEffect;
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));

    plan.rt_shadows.refusal_code = saved_code;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

TEST(LightingCapabilitiesNegativeControl, SilentTierDowngradeAndSilentNonRtRefusalAreRejected) {
    LightingTierPlan downgraded =
        ResolveLightingTier(MakeRtCapableGpu(6144u), LightingTier::UltraRt);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(downgraded));

    const std::string saved_downgrade = downgraded.downgrade_reason;
    downgraded.downgrade_reason.clear();
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(downgraded));
    downgraded.downgrade_reason = saved_downgrade;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(downgraded));

    LightingTierPlan high_plan = ResolveLightingTier(MakeGtx1060Floor(), LightingTier::High);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(high_plan));

    const RtEffectStatus saved_volumetric = high_plan.volumetric_lighting;
    high_plan.volumetric_lighting.effective = false;
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(high_plan));
    high_plan.volumetric_lighting = saved_volumetric;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(high_plan));
}

TEST(LightingCapabilitiesNegativeControl, MismatchedVramClassAndUncomputedVolumetricAreRejected) {
    LightingTierPlan plan = ResolveLightingTier(MakeGtx1060Floor(), LightingTier::High);
    ASSERT_TRUE(VerifyTruthfulCapabilityReport(plan));

    plan.vram_class = VramClass::Mid8GiB;
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.vram_class = VramClass::Floor6GiB;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));

    plan.capabilities.supports_compute = false;
    EXPECT_FALSE(VerifyTruthfulCapabilityReport(plan));
    plan.capabilities.supports_compute = true;
    EXPECT_TRUE(VerifyTruthfulCapabilityReport(plan));
}

} // namespace
