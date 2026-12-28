#include "../Atmosphere.h"
#include "../../RenderContext.h"
#include "../../Shader.h"
#include "../../SkyAtmosphereLut.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "Compute.h"
#include "KitTexture.h"
#include "LegacyLabels.h"
#include "Resources.h"

#include <array>
#include <chrono>
#include <cstring>
#include <glad/glad.h>
#include <limits>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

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
    const ComputeDispatch command{.program = program.handle(),
                                  .x = static_cast<u32>((shape.width + 7) / 8),
                                  .y = static_cast<u32>((shape.height + 7) / 8),
                                  .resources = &textures,
                                  .samples = samples,
                                  .buffers = buffers,
                                  .constants = constants};
    return PassResources::current() ? current_device().graphics().dispatch(command)
                                    : Gl::dispatch(command);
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

bool write_device(PassResources& device, TextureHandle image, std::span<const Vec3> pixels) {
    return device.write(
        image, std::span(reinterpret_cast<const float*>(pixels.data()), pixels.size() * 3));
}

// No device copies three packed floats into an image of halves, so these go through memory.
bool read_and_write(PassResources& device,
                    BufferHandle output,
                    TextureHandle image,
                    std::span<Vec3> pixels) {
    return device.read(output, std::as_writable_bytes(pixels)) &&
           write_device(device, image, pixels);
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

PassResources* Atmosphere::device() const {
    return PassResources::owner(m_skyview_tex);
}

void Atmosphere::reset() {
    release_deferred_readback();
    m_skyview_readback.shutdown();
    m_device_read_tag = 0;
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
    if (device()) {
        ctx.sky_view = m_skyview_tex;
        ctx.transmittance = m_transmittance_tex;
        return;
    }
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
    return m_textures.valid(m_transmittance_tex) && m_textures.valid(m_multiscatter_tex) &&
           m_textures.valid(m_skyview_tex);
}

bool Atmosphere::ensure_textures() {
    // A failed initial readback leaves all three allocations available for CPU upload.
    if (ready())
        return true;
    std::optional<Gl::TextureUnpack> unpack;
    if (!PassResources::current())
        unpack.emplace();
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
    if (auto* other = device())
        return write_device(*other, m_transmittance_tex, transmittance) &&
               write_device(*other, m_multiscatter_tex, multiscatter) &&
               write_device(*other, m_skyview_tex, sky);
    const Gl::TextureUnpack unpack;
    write_texture(transmittance_texture(), kTransmittance, transmittance.data());
    write_texture(multiscatter_texture(), kMultiscatter, multiscatter.data());
    write_texture(sky_view_texture(), kSkyView, sky.data());
    return true;
}

bool Atmosphere::update_sky_view(std::span<const Vec3> sky) const {
    if (readback_pending() || sky.size_bytes() != kSkyViewBytes)
        return false;
    if (auto* other = device())
        return write_device(*other, m_skyview_tex, sky);
    const auto texture = sky_view_texture();
    if (!texture)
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
    // Complete each startup upload before the next kernel reuses the shared storage.
    const auto publish = [&](TextureHandle image, LutShape shape) {
        if (auto* other = device()) {
            std::vector<Vec3> pixels(shape.bytes() / sizeof(Vec3));
            return read_and_write(*other, output, image, pixels);
        }
        if (!upload_from_gpu(output, Gl::Resources::name(m_textures, image), shape))
            return false;
        glMemoryBarrier(GL_ALL_BARRIER_BITS);
        return true;
    };
    if (!dispatch_lut(m_transmittance_compute_prog, kTransmittance, output, m_textures) ||
        !publish(m_transmittance_tex, kTransmittance))
        return false;
    const std::array samples{SampleView{m_transmittance_tex}};
    if (!dispatch_lut(m_multiscatter_compute_prog, kMultiscatter, output, m_textures, samples) ||
        !publish(m_multiscatter_tex, kMultiscatter))
        return false;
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
    if (!device())
        glActiveTexture(GL_TEXTURE1);
    return true;
}

bool Atmosphere::upload_sky_view_from_gpu() const {
    return upload_from_gpu(m_output.handle(), sky_view_texture(), kSkyView);
}

std::uint64_t Atmosphere::completed_synchronous_tag() const {
    if (device())
        return m_device_read_tag == m_skyview_request_tag ? m_device_read_tag : 0;
    return m_skyview_readback.consumed(m_skyview_request_tag, kSkyViewBytes) ? m_skyview_request_tag
                                                                             : 0;
}

bool Atmosphere::build_sky_view_gpu(std::string_view kernel, const Vec3& sun, std::span<Vec3> sky) {
    if (sky.size_bytes() != kSkyViewBytes || !dispatch_sky_view_gpu(kernel, sun))
        return false;
    if (auto* other = device()) {
        const auto tag = ++m_skyview_request_tag;
        if (!read_and_write(*other, m_output.handle(), m_skyview_tex, sky))
            return false;
        m_device_read_tag = tag;
        return true;
    }
    if (!upload_sky_view_from_gpu() || !m_skyview_readback.ensure(kSkyViewBytes) ||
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
    return m_device_pending || (m_deferred && m_deferred->fence);
}

bool Atmosphere::deferred_mapping_retained() const {
    if (device())
        return m_skyview_readback.initialized();
    return m_deferred && m_deferred->mapped;
}

void Atmosphere::release_deferred_readback() {
    m_deferred.reset();
    m_device_pending = false;
    if (device())
        m_skyview_readback.shutdown();
}

bool Atmosphere::submit_deferred_sky_view(std::string_view kernel, const Vec3& sun) {
    if (readback_pending() || !ready())
        return false;
    if (device()) {
        if (!m_skyview_readback.ensure(kSkyViewBytes) || !dispatch_sky_view_gpu(kernel, sun) ||
            !m_skyview_readback.begin() ||
            !m_skyview_readback.copy_region(m_output.handle(), 0, 0, kSkyViewBytes)) {
            release_deferred_readback();
            return false;
        }
        m_skyview_readback.submit();
        m_device_pending = true;
        return true;
    }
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

Atmosphere::DeferredResult Atmosphere::adopt_from_device(std::span<Vec3> sky) {
    const void* mapped = nullptr;
    std::size_t bytes = 0;
    if (sky.size_bytes() == kSkyViewBytes) {
        if (!m_skyview_readback.consume(&mapped, &bytes))
            return DeferredResult::Pending;
        auto* other = device();
        if (other && mapped && bytes == kSkyViewBytes) {
            std::memcpy(sky.data(), mapped, kSkyViewBytes);
            if (write_device(*other, m_skyview_tex, sky)) {
                m_device_pending = false;
                return DeferredResult::Adopted;
            }
        }
    }
    release_deferred_readback();
    return DeferredResult::Failed;
}

Atmosphere::DeferredResult Atmosphere::adopt_deferred_sky_view(std::span<Vec3> sky) {
    if (m_device_pending)
        return adopt_from_device(sky);
    if (!m_deferred || !readback_pending() || sky.size_bytes() != kSkyViewBytes ||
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
