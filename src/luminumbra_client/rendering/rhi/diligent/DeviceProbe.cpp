#include "DeviceProbe.h"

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
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
