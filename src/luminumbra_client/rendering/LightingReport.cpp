#include "rendering/LightingReport.h"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <limits>
#include <sstream>

namespace Luminumbra::Rendering {
namespace {

std::string Text(bool value) {
    return value ? "on" : "off";
}

std::string Text(float value) {
    std::ostringstream out;
    out << std::setprecision(4) << value;
    return out.str();
}

std::string Text(const std::array<float, 3>& value) {
    return Text(value[0]) + "/" + Text(value[1]) + "/" + Text(value[2]);
}

std::string Text(LightingTierPreset value) {
    return std::string(LightingTierName(value));
}

std::string Text(LightingDenoiser value) {
    switch (value) {
        case LightingDenoiser::Off:
            return "off";
        case LightingDenoiser::Nrd:
            return "nrd";
        case LightingDenoiser::DlssRr:
            return "dlss_rr";
    }
    return "unknown";
}

} // namespace

std::vector<LightingReportEntry> DescribeLighting(const ResolvedLightingSettings& report) {
    std::vector<LightingReportEntry> entries;
    const auto add = [&](std::string_view name, const auto& setting) {
        entries.push_back({std::string(name),
                           Text(setting.requested),
                           Text(setting.effective),
                           setting.applied,
                           std::string(LightingRefusalCodeName(setting.refusal_code)),
                           setting.refusal_reason});
    };
    // The binding names every member, so a new setting cannot be left out.
    const auto& [tier,
                 cascades,
                 ao,
                 local,
                 ssr,
                 volumetrics,
                 rt_shadows,
                 rt_reflections,
                 rt_gi,
                 denoiser,
                 exposure,
                 contrast,
                 tint,
                 fill,
                 scatter,
                 bloom] = report;
    add("tier", tier);
    add("cascaded_shadows", cascades);
    add("screen_space_ao", ao);
    add("local_shadows", local);
    add("screen_space_reflections", ssr);
    add("volumetric_lighting", volumetrics);
    add("rt_shadows", rt_shadows);
    add("rt_reflections", rt_reflections);
    add("rt_global_illumination", rt_gi);
    add("denoiser", denoiser);
    add("exposure_bias", exposure);
    add("contrast", contrast);
    add("shadow_tint", tint);
    add("shadow_fill", fill);
    add("atmospheric_scatter_scale", scatter);
    add("bloom_intensity", bloom);
    return entries;
}

std::string RefusedLightingNames(const ResolvedLightingSettings& report) {
    std::string names;
    for (const auto& entry : DescribeLighting(report)) {
        if (entry.applied)
            continue;
        if (!names.empty())
            names += ',';
        names += entry.name;
    }
    return names;
}

std::string DescribeSceneValues(const RuntimeLighting& values) {
    return "exposure_scale=" + Text(values.exposure_scale) + " contrast=" + Text(values.contrast) +
           " shadow_tint=" + Text(values.shadow_tint) + " ambient=" + Text(values.ambient) +
           " scatter=" + Text(values.scatter_scale) + " bloom=" + Text(values.bloom_intensity) +
           " volumetrics=" + (values.volumetric_lighting ? "allowed" : "held_off");
}

std::string DescribeLookValues(const RuntimeLighting& values) {
    return "tone_curve=" + Text(values.tone_curve) + " ramp_low=" + Text(values.ramp_low) +
           " ramp_high=" + Text(values.ramp_high) + " quantization=" + Text(values.quantization) +
           " banding=" + Text(values.banding);
}

std::optional<LightingTierPreset> ParseLightingPreset(std::string_view name) {
    if (name == "low")
        return LightingTierPreset::Low;
    if (name == "high")
        return LightingTierPreset::High;
    if (name == "ultra-rt")
        return LightingTierPreset::UltraRt;
    return std::nullopt;
}

HardwareCapabilities GlLightingHardware(std::string_view vendor,
                                        bool software,
                                        const std::optional<std::uint64_t>& vram_bytes) {
    std::string lower(vendor);
    std::ranges::transform(
        lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const auto has = [&](std::string_view part) {
        return lower.find(part) != std::string::npos;
    };
    HardwareCapabilities hardware;
    hardware.vendor = software                                             ? GpuVendor::Software
                      : has("nvidia")                                      ? GpuVendor::Nvidia
                      : has("ati ") || has("amd") || has("advanced micro") ? GpuVendor::Amd
                      : has("intel")                                       ? GpuVendor::Intel
                                                                           : GpuVendor::Unknown;
    const std::uint64_t mib = vram_bytes.value_or(0) / (1024u * 1024u);
    hardware.vram_mib = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(mib, std::numeric_limits<std::uint32_t>::max()));
    hardware.supports_compute = true; // OpenGL 4.5 is the client's minimum
    return hardware;
}

} // namespace Luminumbra::Rendering
