#include "DeviceProbe.h"

#include <algorithm>
#include <array>
#include <cstdio>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
int rank(AdapterKind kind) {
    switch (kind) {
        case AdapterKind::Discrete:
            return 3;
        case AdapterKind::Integrated:
            return 2;
        case AdapterKind::Unknown:
            return 1;
        case AdapterKind::Software:
            break;
    }
    return 0;
}

void require_limit(std::vector<Refusal>& refusals,
                   const char* feature,
                   std::uint32_t actual,
                   std::uint32_t required) {
    if (actual < required)
        refusals.push_back({feature,
                            "adapter supports " + std::to_string(actual) + ", engine needs " +
                                std::to_string(required)});
}

constexpr auto recorded_runs = std::to_array<VendorRun>({
#include "VendorRuns.inc"
});

std::string hex(std::uint64_t value) {
    std::array<char, 24> text{};
    std::snprintf(text.data(), text.size(), "0x%04llX", static_cast<unsigned long long>(value));
    return text.data();
}

std::string mebibytes(std::uint64_t bytes) {
    return std::to_string(bytes >> 20) + " MiB";
}

const char* backend_name(Backend backend) {
    return backend == Backend::Vulkan ? "vulkan" : "gl";
}

const char* kind_name(AdapterKind kind) {
    switch (kind) {
        case AdapterKind::Unknown:
            break;
        case AdapterKind::Software:
            return "software";
        case AdapterKind::Integrated:
            return "integrated";
        case AdapterKind::Discrete:
            return "discrete";
    }
    return "unknown";
}
} // namespace

const char* failure_name(DeviceFailure failure) {
    switch (failure) {
        case DeviceFailure::None:
            return "none";
        case DeviceFailure::AlreadyActive:
            return "already active";
        case DeviceFailure::NoDriver:
            return "no driver";
        case DeviceFailure::NoAdapter:
            return "no adapter";
        case DeviceFailure::MissingRequirement:
            return "missing requirement";
        case DeviceFailure::CreationFailed:
            return "creation failed";
    }
    return "unknown";
}

std::vector<Refusal> missing_requirements(const AdapterFacts& adapter) {
    std::vector<Refusal> refusals;
    if (!adapter.graphics_queue)
        refusals.push_back({"graphics queue", "adapter has no graphics queue"});
    if (!adapter.compute)
        refusals.push_back({"compute shaders", "adapter does not support them"});
    if (!adapter.independent_blend)
        refusals.push_back({"independent blend", "adapter does not support it"});
    require_limit(refusals, "2D texture size", adapter.max_texture_2d, required_texture_2d);
    require_limit(refusals, "3D texture size", adapter.max_texture_3d, required_texture_3d);
    return refusals;
}

std::vector<Refusal> missing_options(const AdapterFacts& adapter) {
    std::vector<Refusal> refusals;
    if (!adapter.timestamps)
        refusals.push_back({"GPU timestamps", "adapter does not support them"});
    if (!adapter.block_compression)
        refusals.push_back({"BC texture compression", "adapter does not support it"});
    if (!adapter.long_integers)
        refusals.push_back({"64-bit shader integers", "adapter does not support them"});
    return refusals;
}

std::optional<std::size_t> choose_adapter(std::span<const AdapterFacts> adapters) {
    std::optional<std::size_t> best;
    for (std::size_t i = 0; i < adapters.size(); ++i)
        if (missing_requirements(adapters[i]).empty() &&
            (!best || rank(adapters[i].kind) > rank(adapters[*best].kind)))
            best = i;
    return best;
}

std::span<const VendorRun> vendor_runs() {
    return recorded_runs;
}

std::string vendor_name(std::uint32_t vendor_id) {
    const auto found = std::ranges::find(recorded_runs, vendor_id, &VendorRun::vendor_id);
    return found != recorded_runs.end() ? std::string(found->name) : "vendor " + hex(vendor_id);
}

std::string hardware_status(const AdapterFacts& adapter, std::span<const VendorRun> runs) {
    if (adapter.kind == AdapterKind::Software)
        return "software driver";
    const auto found = std::ranges::find(runs, adapter.vendor_id, &VendorRun::vendor_id);
    if (found == runs.end() || found->run.empty())
        return "untested";
    return "recorded run: " + std::string(found->run);
}

std::string memory_report(const MemoryUse& peak) {
    return "peak memory: " + mebibytes(peak.used_bytes) +
           "\nmemory budget: " + mebibytes(peak.budget_bytes);
}

std::string capability_report(const CapabilitySnapshot& snapshot) {
    const auto& adapter = snapshot.adapter;
    std::string text =
        "requested: " + std::string(backend_name(snapshot.requested)) +
        "\neffective: " + (snapshot.effective ? backend_name(*snapshot.effective) : "none") +
        "\nfailure: " + failure_name(snapshot.failure);
    if (!adapter.name.empty())
        text += "\nadapter: " + adapter.name + "\nvendor: " + vendor_name(adapter.vendor_id) +
                " (" + hex(adapter.vendor_id) + ")\nkind: " + kind_name(adapter.kind) +
                "\nhardware status: " + hardware_status(adapter);
    if (snapshot.effective) {
        text += "\ndriver: " + (adapter.driver.empty() ? "not named" : adapter.driver) +
                "\ndriver version: " + hex(adapter.driver_version) +
                "\nfeature bits: " + hex(adapter.feature_bits) +
                "\nlocal memory: " + mebibytes(adapter.local_memory_bytes);
        text += "\nAPI: " + std::to_string(snapshot.api_major) + "." +
                std::to_string(snapshot.api_minor) +
                "\nvalidation layer: " + (snapshot.validation ? "loaded" : "not loaded");
    }
    for (const auto& refusal : snapshot.refusals)
        text += "\nrefused " + refusal.feature + ": " + refusal.reason;
    return text;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
