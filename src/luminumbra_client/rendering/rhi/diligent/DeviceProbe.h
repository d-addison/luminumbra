#pragma once

#include "../RhiBackend.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// What an adapter offers and whether it can run the engine. No Diligent type
// appears here, so the rules can be tested with made-up adapters.
namespace Luminumbra::Rendering::Rhi::DiligentBackend {

enum class AdapterKind {
    Unknown,
    Software,
    Integrated,
    Discrete
};

struct AdapterFacts {
    std::uint32_t id = 0; // The driver's own position in its list.
    std::string name;
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
    AdapterKind kind = AdapterKind::Unknown;
    std::uint64_t local_memory_bytes = 0;
    std::uint32_t max_texture_2d = 0;
    std::uint32_t max_texture_3d = 0;
    bool graphics_queue = false;
    bool compute = false;
    bool independent_blend = false;
    // Useful but not required.
    bool timestamps = false;
    bool block_compression = false;
    bool long_integers = false; // 64-bit integers in shaders.
};

struct Refusal {
    std::string feature;
    std::string reason;
};

enum class DeviceFailure {
    None,
    AlreadyActive,      // This process already holds the one permitted device.
    NoDriver,           // The Vulkan loader or driver did not answer.
    NoAdapter,          // The driver answered but listed no adapter.
    MissingRequirement, // Every adapter was refused. See the refusals.
    CreationFailed,     // An accepted adapter failed to create a device.
};

const char* failure_name(DeviceFailure failure);

struct CapabilitySnapshot {
    Backend requested = Backend::Vulkan;
    // Empty unless a device is live. It never repeats the request by default.
    std::optional<Backend> effective;
    AdapterFacts adapter;
    std::uint32_t api_major = 0;
    std::uint32_t api_minor = 0;
    bool validation = false; // The layer is loaded, not merely requested.
    DeviceFailure failure = DeviceFailure::None;
    std::vector<Refusal> refusals; // Why a device or an optional feature is absent.
};

// Texture limits match what OpenGL 4.5 guarantees, so no asset that loads today
// can fail only because the other backend was chosen.
inline constexpr std::uint32_t required_texture_2d = 16384;
inline constexpr std::uint32_t required_texture_3d = 2048;

// Empty when the adapter can run the engine.
std::vector<Refusal> missing_requirements(const AdapterFacts& adapter);
std::vector<Refusal> missing_options(const AdapterFacts& adapter);

// Best usable adapter: discrete, then integrated, then unknown, then software.
// Ties keep driver order. Empty when none is usable.
std::optional<std::size_t> choose_adapter(std::span<const AdapterFacts> adapters);

// One row of VendorRuns.inc. An empty run means that nobody has recorded one.
struct VendorRun {
    std::uint32_t vendor_id;
    std::string_view name;
    std::string_view run;
};
std::span<const VendorRun> vendor_runs();
std::string vendor_name(std::uint32_t vendor_id);

// "software driver", "untested", or "recorded run: " and its evidence. Running here
// and now is no evidence, so a live device of an unlisted vendor is still untested.
std::string hardware_status(const AdapterFacts& adapter,
                            std::span<const VendorRun> runs = vendor_runs());

// Plain lines for logs and test failures: what was asked, what is live, on which
// adapter, its hardware status, and everything that was refused.
std::string capability_report(const CapabilitySnapshot& snapshot);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
