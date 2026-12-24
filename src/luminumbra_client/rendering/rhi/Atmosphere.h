#pragma once

#include "../RenderResourceRegistry.h"
#include "AsyncReadbackRing.h"
#include "Compute.h"
#include "Program.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace Luminumbra::Rendering {
struct RenderContext;
}

namespace Luminumbra::Rendering::Rhi {
class PassResources;

// The host owns the embedded sources and the sun/ambient publication policy.
// All three kernels share one tightly packed RGB output on the context thread.
class Atmosphere {
public:
    struct Kernels {
        std::string_view transmittance, multiscatter, sky_view;
    };
    enum class DeferredResult {
        Pending,
        Adopted,
        Failed
    };

    Atmosphere();
    ~Atmosphere();
    Atmosphere(const Atmosphere&) = delete;
    Atmosphere& operator=(const Atmosphere&) = delete;
    void reset();

    void prewarm(Kernels kernels);
    [[nodiscard]] bool
    build_sky_lut_gpu_init(Kernels kernels, const Vec3& sun, std::span<Vec3> sky);
    [[nodiscard]] bool
    build_sky_view_gpu(std::string_view kernel, const Vec3& sun, std::span<Vec3> sky);
    [[nodiscard]] bool submit_deferred_sky_view(std::string_view kernel, const Vec3& sun);
    [[nodiscard]] DeferredResult adopt_deferred_sky_view(std::span<Vec3> sky);
    void release_deferred_readback();
    bool readback_pending() const;
    bool deferred_mapping_retained() const;
    std::uint64_t completed_synchronous_tag() const;

    [[nodiscard]] bool upload_textures(std::span<const Vec3> transmittance,
                                       std::span<const Vec3> multiscatter,
                                       std::span<const Vec3> sky);
    [[nodiscard]] bool update_sky_view(std::span<const Vec3> sky) const;
    bool ready() const;
    void populate_sky(RenderContext& ctx) const;
    // Native names for synchronous texture inspection.
    u32 transmittance_texture() const;
    u32 multiscatter_texture() const;
    u32 sky_view_texture() const;

private:
    bool ensure_textures();
    bool ensure_skyview_compute_resources(std::string_view kernel);
    bool ensure_base_programs(Kernels kernels);
    bool dispatch_sky_view_gpu(std::string_view kernel, const Vec3& sun);
    bool upload_sky_view_from_gpu() const;
    DeferredResult adopt_from_device(std::span<Vec3> sky);
    // Null when OpenGL holds the images.
    PassResources* device() const;

    RenderResourceRegistry m_textures;
    TextureHandle m_transmittance_tex, m_multiscatter_tex, m_skyview_tex;
    Program m_skyview_compute_prog{};
    Program m_transmittance_compute_prog{};
    Program m_multiscatter_compute_prog{};
    StorageBuffer m_output;
    AsyncReadbackRing m_skyview_readback;
    std::uint64_t m_skyview_request_tag = 0;
    // Another device reads a synchronous result at once, and uses the ring for a deferred one.
    std::uint64_t m_device_read_tag = 0;
    bool m_device_pending = false;

    // At most one pending copy may refer to the current output generation.
    struct DeferredCopy;
    std::unique_ptr<DeferredCopy> m_deferred;
};

} // namespace Luminumbra::Rendering::Rhi
