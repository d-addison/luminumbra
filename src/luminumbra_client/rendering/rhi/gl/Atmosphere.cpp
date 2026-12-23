#include "../Atmosphere.h"
#include "../../RenderContext.h"
#include "../../Shader.h"
#include "../../SkyAtmosphereLut.h"
#include "Compute.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <array>
#include <chrono>
#include <cstring>
#include <glad/glad.h>
#include <limits>
#include <thread>
#include <utility>

namespace Luminumbra::Rendering::Rhi {
namespace {
struct LutShape {
    int width, height;
    const char* label;

    constexpr std::size_t bytes() const {
        return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * sizeof(Vec3);
    }
};
constexpr LutShape kTransmittance{SkyAtmosphereLut::kTransmittanceWidth,
                                  SkyAtmosphereLut::kTransmittanceHeight,
                                  "sky.lut.transmittance"};
constexpr LutShape kMultiscatter{SkyAtmosphereLut::kMultiScatterWidth,
                                 SkyAtmosphereLut::kMultiScatterHeight,
                                 "sky.lut.multiscatter"};
constexpr LutShape kSkyView{
    SkyAtmosphereLut::kSkyViewWidth, SkyAtmosphereLut::kSkyViewHeight, "sky.lut.skyview"};
constexpr auto kSkyViewBytes = kSkyView.bytes();
static_assert(sizeof(Vec3) == 3u * sizeof(float));
static_assert(kSkyViewBytes == 248832 && kSkyViewBytes >= kTransmittance.bytes() &&
              kSkyViewBytes >= kMultiscatter.bytes());
static_assert(kSkyViewBytes <= static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()));

TextureHandle allocate_texture(RenderResourceRegistry& textures, LutShape shape) {
    return textures.create_texture(shape.label,
                                   {.width = static_cast<u32>(shape.width),
                                    .height = static_cast<u32>(shape.height),
                                    .format = StorageFormat::RGB16F,
                                    .min_filter = SamplerFilter::Linear,
                                    .mag_filter = SamplerFilter::Linear,
                                    .wrap_s = SamplerWrap::Repeat,
                                    .wrap_t = SamplerWrap::ClampToEdge,
                                    .debug_label = shape.label});
}

void write_texture(GLuint texture, LutShape shape, const void* pixels) {
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, shape.width, shape.height, GL_RGB, GL_FLOAT, pixels);
    glBindTexture(GL_TEXTURE_2D, 0);
}

Program compile_compute(std::string_view source, ComputeLayout layout) {
    auto program = CreateCachedComputeProgram(source).program;
    if (!program || !prepare_compute(program.handle(), std::move(layout)))
        return {};
    return program;
}

bool dispatch_lut(const Program& program,
                  LutShape shape,
                  BufferHandle output,
                  const RenderResourceRegistry& textures,
                  std::span<const SampleView> samples = std::span<const SampleView>(),
                  std::span<const ComputeValue> constants = std::span<const ComputeValue>()) {
    const std::array buffers{BufferView{output, NextUse::Storage | NextUse::CopySource}};
    return Gl::dispatch({.program = program.handle(),
                         .x = static_cast<u32>((shape.width + 7) / 8),
                         .y = static_cast<u32>((shape.height + 7) / 8),
                         .resources = &textures,
                         .samples = samples,
                         .buffers = buffers,
                         .constants = constants});
}

GLuint copy_source(BufferHandle output, LutShape shape) {
    return Gl::transitioned_buffer(
        output, BufferUsage::Storage, NextUse::CopySource, shape.bytes());
}

// RGB16F cannot be image-stored. The shared storage buffer doubles as a tightly
// packed pixel source, which needs visibility in addition to buffer-copy visibility.
bool upload_from_gpu(BufferHandle output, GLuint texture, LutShape shape) {
    const auto ssbo = copy_source(output, shape);
    if (!ssbo || !texture)
        return false;
    glMemoryBarrier(GL_PIXEL_BUFFER_BARRIER_BIT);
    const Gl::TextureUnpack unpack;
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, ssbo);
    write_texture(texture, shape, nullptr);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    return true;
}
} // namespace

struct Atmosphere::DeferredCopy {
    GLuint buffer = 0;
    void* mapped = nullptr;
    GLsync fence = nullptr;
    BufferHandle source;

    DeferredCopy() = default;
    DeferredCopy(const DeferredCopy&) = delete;
    DeferredCopy& operator=(const DeferredCopy&) = delete;
    ~DeferredCopy() {
        if (fence)
            glDeleteSync(fence);
        if (mapped) {
            glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
            glUnmapBuffer(GL_COPY_WRITE_BUFFER);
            glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        }
        if (buffer)
            glDeleteBuffers(1, &buffer);
    }

    bool allocate() {
        glGenBuffers(1, &buffer);
        if (!buffer)
            return false;
        glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
        Gl::label_gl_object(GL_BUFFER, buffer, "sky.lut.deferred_readback");
        constexpr GLbitfield flags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        constexpr auto bytes = static_cast<GLsizeiptr>(kSkyViewBytes);
        glBufferStorage(GL_COPY_WRITE_BUFFER, bytes, nullptr, flags);
        mapped = glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, bytes, flags);
        glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        return mapped != nullptr;
    }
};

Atmosphere::Atmosphere() = default;
Atmosphere::~Atmosphere() = default;

void Atmosphere::reset() {
    release_deferred_readback();
    m_skyview_readback.shutdown();
    m_output.reset();
    m_skyview_compute_prog.reset();
    m_transmittance_compute_prog.reset();
    m_multiscatter_compute_prog.reset();
    m_textures.reset();
    m_transmittance_tex = {};
    m_multiscatter_tex = {};
    m_skyview_tex = {};
}

void Atmosphere::populate_sky(RenderContext& ctx) const {
    if (!ctx.registry)
        return;
    ctx.sky_view = Gl::Resources::import_texture(*ctx.registry, "sky_view_lut", sky_view_texture());
    ctx.transmittance =
        Gl::Resources::import_texture(*ctx.registry, "transmittance_lut", transmittance_texture());
}

u32 Atmosphere::transmittance_texture() const {
    return Gl::Resources::name(m_textures, m_transmittance_tex);
}
u32 Atmosphere::multiscatter_texture() const {
    return Gl::Resources::name(m_textures, m_multiscatter_tex);
}
u32 Atmosphere::sky_view_texture() const {
    return Gl::Resources::name(m_textures, m_skyview_tex);
}

bool Atmosphere::ready() const {
    return transmittance_texture() && multiscatter_texture() && sky_view_texture();
}

bool Atmosphere::ensure_textures() {
    // A failed initial readback leaves all three allocations available for CPU upload.
    if (ready())
        return true;
    const Gl::TextureUnpack unpack;
    m_transmittance_tex = allocate_texture(m_textures, kTransmittance);
    m_multiscatter_tex = allocate_texture(m_textures, kMultiscatter);
    m_skyview_tex = allocate_texture(m_textures, kSkyView);
    if (ready())
        return true;
    m_textures.reset();
    return false;
}

bool Atmosphere::upload_textures(std::span<const Vec3> transmittance,
                                 std::span<const Vec3> multiscatter,
                                 std::span<const Vec3> sky) {
    if (readback_pending() || transmittance.size_bytes() != kTransmittance.bytes() ||
        multiscatter.size_bytes() != kMultiscatter.bytes() || sky.size_bytes() != kSkyViewBytes ||
        !ensure_textures())
        return false;
    const Gl::TextureUnpack unpack;
    write_texture(transmittance_texture(), kTransmittance, transmittance.data());
    write_texture(multiscatter_texture(), kMultiscatter, multiscatter.data());
    write_texture(sky_view_texture(), kSkyView, sky.data());
    return true;
}

bool Atmosphere::update_sky_view(std::span<const Vec3> sky) const {
    const auto texture = sky_view_texture();
    if (!texture || readback_pending() || sky.size_bytes() != kSkyViewBytes)
        return false;
    const Gl::TextureUnpack unpack;
    write_texture(texture, kSkyView, sky.data());
    return true;
}

bool Atmosphere::ensure_skyview_compute_resources(std::string_view kernel) {
    if (!m_skyview_compute_prog) {
        m_skyview_compute_prog =
            compile_compute(kernel,
                            {.name = kSkyView.label,
                             .samples = {{"u_transmittance", ViewDimension::Image2D},
                                         {"u_multiscatter", ViewDimension::Image2D}},
                             .buffers = {{0, Access::Write, kSkyViewBytes}},
                             .constants = {{"u_sunDir", ValueType::Float3}}});
        if (!m_skyview_compute_prog)
            return false;
    }
    return m_output.handle() || m_output.allocate(kSkyViewBytes, "sky.lut.compute_ssbo");
}

bool Atmosphere::ensure_base_programs(Kernels kernels) {
    if (!m_transmittance_compute_prog)
        m_transmittance_compute_prog =
            compile_compute(kernels.transmittance,
                            {.name = kTransmittance.label,
                             .buffers = {{0, Access::Write, kTransmittance.bytes()}}});
    if (!m_multiscatter_compute_prog)
        m_multiscatter_compute_prog =
            compile_compute(kernels.multiscatter,
                            {.name = kMultiscatter.label,
                             .samples = {{"u_transmittance", ViewDimension::Image2D}},
                             .buffers = {{0, Access::Write, kMultiscatter.bytes()}}});
    return m_transmittance_compute_prog && m_multiscatter_compute_prog;
}

void Atmosphere::prewarm(Kernels kernels) {
    ensure_skyview_compute_resources(kernels.sky_view);
    ensure_base_programs(kernels);
}

bool Atmosphere::build_sky_lut_gpu_init(Kernels kernels, const Vec3& sun, std::span<Vec3> sky) {
    if (readback_pending() || sky.size_bytes() != kSkyViewBytes ||
        !ensure_skyview_compute_resources(kernels.sky_view) || !ensure_base_programs(kernels) ||
        !ensure_textures())
        return false;

    const auto output = m_output.handle();
    if (!dispatch_lut(m_transmittance_compute_prog, kTransmittance, output, m_textures) ||
        !upload_from_gpu(output, transmittance_texture(), kTransmittance))
        return false;
    // Complete each startup upload before the next kernel reuses the shared storage.
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    const std::array samples{SampleView{m_transmittance_tex}};
    if (!dispatch_lut(m_multiscatter_compute_prog, kMultiscatter, output, m_textures, samples) ||
        !upload_from_gpu(output, multiscatter_texture(), kMultiscatter))
        return false;
    glMemoryBarrier(GL_ALL_BARRIER_BITS);
    return build_sky_view_gpu(kernels.sky_view, sun, sky);
}

bool Atmosphere::dispatch_sky_view_gpu(std::string_view kernel, const Vec3& sun) {
    if (readback_pending() || !ready() || !ensure_skyview_compute_resources(kernel))
        return false;
    const std::array samples{SampleView{m_transmittance_tex}, SampleView{m_multiscatter_tex}};
    const std::array constants{ComputeValue{sun}};
    if (!dispatch_lut(
            m_skyview_compute_prog, kSkyView, m_output.handle(), m_textures, samples, constants))
        return false;
    // Preserve the last sky sampler as the active unit for the subsequent upload.
    glActiveTexture(GL_TEXTURE1);
    return true;
}

bool Atmosphere::upload_sky_view_from_gpu() const {
    return upload_from_gpu(m_output.handle(), sky_view_texture(), kSkyView);
}

std::uint64_t Atmosphere::completed_synchronous_tag() const {
    return m_skyview_readback.consumed(m_skyview_request_tag, kSkyViewBytes) ? m_skyview_request_tag
                                                                             : 0;
}

bool Atmosphere::build_sky_view_gpu(std::string_view kernel, const Vec3& sun, std::span<Vec3> sky) {
    if (sky.size_bytes() != kSkyViewBytes || !dispatch_sky_view_gpu(kernel, sun) ||
        !upload_sky_view_from_gpu() || !m_skyview_readback.ensure(kSkyViewBytes) ||
        !m_skyview_readback.begin())
        return false;
    const bool copied = m_skyview_readback.copy_region(m_output.handle(), 0, 0, kSkyViewBytes);
    const auto request_tag = ++m_skyview_request_tag;
    m_skyview_readback.submit(request_tag);
    if (!copied)
        return false;
    glFlush();
    // A previous timeout can still signal. Consume its slot without publishing its sun.
    const auto readback_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    do {
        const void* mapped = nullptr;
        std::size_t mapped_bytes = 0;
        std::uint64_t result_tag = 0;
        if (m_skyview_readback.consume(&mapped, &mapped_bytes, &result_tag) &&
            result_tag == request_tag) {
            if (!mapped || mapped_bytes != kSkyViewBytes)
                return false;
            std::memcpy(sky.data(), mapped, kSkyViewBytes);
            return true;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < readback_deadline);
    return false;
}

bool Atmosphere::readback_pending() const {
    return m_deferred && m_deferred->fence;
}

bool Atmosphere::deferred_mapping_retained() const {
    return m_deferred && m_deferred->mapped;
}

void Atmosphere::release_deferred_readback() {
    m_deferred.reset();
}

bool Atmosphere::submit_deferred_sky_view(std::string_view kernel, const Vec3& sun) {
    if (readback_pending() || !ready())
        return false;
    if (!m_deferred) {
        auto pending = std::make_unique<DeferredCopy>();
        if (!pending->allocate())
            return false;
        m_deferred = std::move(pending);
    }
    if (!dispatch_sky_view_gpu(kernel, sun)) {
        release_deferred_readback();
        return false;
    }
    const auto ssbo = copy_source(m_output.handle(), kSkyView);
    if (!ssbo) {
        release_deferred_readback();
        return false;
    }
    glBindBuffer(GL_COPY_READ_BUFFER, ssbo);
    glBindBuffer(GL_COPY_WRITE_BUFFER, m_deferred->buffer);
    glCopyBufferSubData(
        GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, static_cast<GLsizeiptr>(kSkyViewBytes));
    glBindBuffer(GL_COPY_READ_BUFFER, 0);
    glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
    m_deferred->fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!m_deferred->fence) {
        release_deferred_readback();
        return false;
    }
    m_deferred->source = m_output.handle();
    glFlush();
    return true;
}

Atmosphere::DeferredResult Atmosphere::adopt_deferred_sky_view(std::span<Vec3> sky) {
    if (!readback_pending() || sky.size_bytes() != kSkyViewBytes ||
        m_deferred->source != m_output.handle()) {
        release_deferred_readback();
        return DeferredResult::Failed;
    }
    const GLenum status = glClientWaitSync(m_deferred->fence, 0, 0);
    if (status == GL_TIMEOUT_EXPIRED)
        return DeferredResult::Pending;
    if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) {
        release_deferred_readback();
        return DeferredResult::Failed;
    }
    glDeleteSync(m_deferred->fence);
    m_deferred->fence = nullptr;
    std::memcpy(sky.data(), m_deferred->mapped, kSkyViewBytes);
    if (!upload_sky_view_from_gpu()) {
        release_deferred_readback();
        return DeferredResult::Failed;
    }
    return DeferredResult::Adopted;
}
} // namespace Luminumbra::Rendering::Rhi
