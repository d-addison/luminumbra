#include "rendering/rhi/FarDraw.h"
#include "Compute.h"
#include "FarTilePool.h"
#include "FarVolumeGlBackend.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "app/FrameAttribution.h"
#include "core/Log.h"
#include "luminumbra_common/core/CaptureContentPaths.h"
#include "rendering/AttributedGl.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/FarWorldSelection.h"
#include "rendering/GBufferTargets.h"
#include "rendering/PerfLeverEnvironment.h"
#include "rendering/ShadowCascadeSchedule.h"
#include "rendering/passes/HizPyramidPass.h"
#include "rendering/passes/LuminanceMeterPass.h"
#include "rendering/passes/PassGlHelpers.h"
#include "rendering/rhi/Program.h"
#include "rendering/rhi/TerrainPool.h"

#include <glad/glad.h>
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <exception>
#include <limits>
#include <new>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace Luminumbra::Rendering {
namespace Rhi {
namespace Gl {

using CountedElements = void(GLAPIENTRY*)(GLenum, GLenum, const void*, GLintptr, GLsizei, GLsizei);
CountedElements terrain_count_entry();
void submit_elements(
    CountedElements counted, GLuint commands, GLuint counts, u32 first, u32 capacity, u32 bin);

// The command remains byte-identical to the validated input. In particular
// baseInstance is an index in the original origin or tile record store.
struct TerrainCandidate {
    Vec4 center{}, radius{};
    TerrainStream::Command command{};
    u32 bucket = 0, first = 0, deferred = 0;

    void enclose(Vec3 origin, Vec3 lo, Vec3 hi);
};
static_assert(sizeof(TerrainCandidate) == 64 && offsetof(TerrainCandidate, command) == 32);

class TerrainOcclusion final : public TerrainStream::Occlusion {
public:
    using View = TerrainStream::OcclusionView;
    static constexpr auto camera = static_cast<std::size_t>(ShadowMap::CASCADE_COUNT);
    struct PyramidHistory {
        bool valid = false;
        u64 frame = 0, resize = 0;
        Vec3 eye{}, forward{};
        Mat4 matrix{1.f};
        Hiz::Extent extent{};
        StorageImage shadow;
        bool consecutive(const View& view) const;
    };

    bool prepare(const std::filesystem::path& root);
    bool available() const override {
        return counted != nullptr;
    }
    void reset() override;
    void begin(const View& view) override;
    void seed() override;
    bool submit_visible(TerrainPool& pool,
                        const TerrainStream::Submission& submission,
                        std::span<const u32> arrays,
                        u32 origins) override;
    void bind_far() override {
        ladder = fresh ? this : nullptr;
    }
    bool select_layer();
    bool build();
    bool upload(std::span<const TerrainCandidate> items);
    enum class TerrainCullStep {
        Predict,
        Confirm,
        Far,
        Scatter
    };
    bool compact(TerrainCullStep step);
    void issue(u32 first, u32 capacity, u32 bucket) const;
    bool begin_primitives() override;
    bool submit_far(std::size_t count) noexcept;

    static thread_local TerrainOcclusion* ladder;
    std::array<TerrainCandidate, kFarDrawRecordCapacity> tiles{};
    std::vector<TerrainCandidate> chunks;
    std::array<PyramidHistory, camera + 1> history;
    std::size_t layer = camera;
    bool enabled = false, fresh = false, diagnostics = false;
    CountedElements counted = nullptr;
    StorageBuffer candidates, commands, counts;

private:
    bool build_shadow(PyramidHistory& target);
    std::filesystem::path m_root;
    View m_view{};
    std::array<Mat4, camera> m_lights{};
    Mat4 m_matrix{1.f};
    HizPyramidPass m_camera;
    Program m_shadow, m_cull;
    std::size_t m_capacity = 0;
    u32 m_count = 0;
    GLuint m_commands = 0, m_counts = 0;
    struct PrimitiveSample {
        GLuint id = 0;
        u64 frame = 0;
        ~PrimitiveSample() {
            if (id)
                glDeleteQueries(1, &id);
        }
    };
    std::array<std::array<PrimitiveSample, 4>, 2> m_queries{};
};

namespace {
// The compute encoder unbinds its inputs on exit. Preserve the active raster
// program, material textures and borrowed storage ranges across both dispatches.
struct TerrainBindings {
    bool pending = true;
    GLint program{}, generic{};
    struct SavedStorageRange {
        GLint name{};
        GLint64 offset{}, bytes{};
    };
    std::array<SavedStorageRange, 3> buffers{};
    // Binding zero with DSA releases every texture target on that unit.
    static constexpr std::array<GLenum, 5> targets{GL_TEXTURE_BINDING_2D,
                                                   GL_TEXTURE_BINDING_2D_ARRAY,
                                                   GL_TEXTURE_BINDING_3D,
                                                   GL_TEXTURE_BINDING_CUBE_MAP,
                                                   GL_TEXTURE_BINDING_BUFFER};
    std::array<std::array<GLint, targets.size()>, 2> textures{};
    std::array<GLint, 2> samplers{};
    GLint image{}, level{}, layered{}, layer{}, access{}, format{};

    TerrainBindings() {
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        for (GLuint i = 0; i < buffers.size(); ++i) {
            auto& slot = buffers[i];
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, i, &slot.name);
            if (slot.name) {
                glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, i, &slot.offset);
                glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, i, &slot.bytes);
            }
        }
        GLint active = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        for (GLuint i = 0; i < textures.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            for (std::size_t j = 0; j < targets.size(); ++j)
                glGetIntegerv(targets[j], &textures[i][j]);
            glGetIntegeri_v(GL_SAMPLER_BINDING, i, &samplers[i]);
        }
        glActiveTexture(static_cast<GLenum>(active));
        glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 0, &image);
        if (!image)
            return;
        glGetIntegeri_v(GL_IMAGE_BINDING_LEVEL, 0, &level);
        glGetIntegeri_v(GL_IMAGE_BINDING_LAYERED, 0, &layered);
        glGetIntegeri_v(GL_IMAGE_BINDING_LAYER, 0, &layer);
        glGetIntegeri_v(GL_IMAGE_BINDING_ACCESS, 0, &access);
        glGetIntegeri_v(GL_IMAGE_BINDING_FORMAT, 0, &format);
    }

    void restore() const {
        AttributedGl::UseProgram(glUseProgram, static_cast<GLuint>(program));
        for (GLuint i = 0; i < buffers.size(); ++i) {
            const auto& slot = buffers[i];
            const auto name = static_cast<GLuint>(slot.name);
            if (name && slot.bytes > 0)
                glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                                  i,
                                  name,
                                  static_cast<GLintptr>(slot.offset),
                                  static_cast<GLsizeiptr>(slot.bytes));
            else
                glBindBufferBase(GL_SHADER_STORAGE_BUFFER, i, name);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(generic));
        for (GLuint i = 0; i < textures.size(); ++i) {
            for (const auto texture : textures[i]) {
                if (texture)
                    glBindTextureUnit(i, static_cast<GLuint>(texture));
            }
            glBindSampler(i, static_cast<GLuint>(samplers[i]));
        }
        if (image)
            glBindImageTexture(0,
                               static_cast<GLuint>(image),
                               level,
                               static_cast<GLboolean>(layered),
                               layer,
                               static_cast<GLenum>(access),
                               static_cast<GLenum>(format));
    }

    void finish() {
        restore();
        pending = false;
    }

    ~TerrainBindings() {
        if (pending)
            restore();
    }
};

Program
terrain_variant(const std::filesystem::path& path, const char* define, ComputeLayout layout) {
    const Client::Attribution::PhaseScope phase(Client::Attribution::Phase::ShaderLoad);
    const Filesystem::ContentInput file(path);
    if (!file)
        return {};
    std::ostringstream stream;
    stream << file.rdbuf();
    auto source = stream.str();
    const auto line = source.find('\n');
    if (line == std::string::npos)
        return {};
    source.insert(line + 1, std::string("#define ") + define + "\n");
    auto program = create_compute_program(source.c_str());
    if (!program)
        return {};
    program.label(layout.name);
    if (!prepare_compute(program.handle(), std::move(layout)))
        return {};
    return program;
}
} // namespace

thread_local TerrainOcclusion* TerrainOcclusion::ladder = nullptr;

void TerrainCandidate::enclose(Vec3 origin, Vec3 lo, Vec3 hi) {
    if (!glm::all(glm::lessThanEqual(lo, hi))) {
        radius = Vec4(0.f);
        return;
    }
    // Include rounding of the translation, projection and camera-relative
    // subtraction even when two large values nearly cancel.
    const Vec3 scale = glm::abs(origin) + glm::max(glm::abs(lo), glm::abs(hi));
    const float guard =
        64.f * std::numeric_limits<float>::epsilon() * (1.f + scale.x + scale.y + scale.z);
    center = Vec4(origin + (lo + hi) * .5f, 1.f);
    radius = Vec4((hi - lo) * .5f + guard, 1.f);
}

bool TerrainOcclusion::PyramidHistory::consecutive(const View& view) const {
    return valid && frame + 1 == view.frame && resize == view.resize &&
           extent == Hiz::Extent{view.width, view.height} &&
           glm::distance(view.eye, eye) < ShadowCascadeSchedule::kJumpDistanceM &&
           glm::dot(view.forward, forward) >= ShadowCascadeSchedule::kSnapTurnCosine;
}

// Prefix of four reserved words, one count per block, then a bit per command.
static_assert(TerrainPool::kMaxBlocks == 16);
constexpr std::size_t count_bytes(std::size_t commands) {
    return (4 + TerrainPool::kMaxBlocks + (commands + 31) / 32) * sizeof(u32);
}

bool TerrainOcclusion::prepare(const std::filesystem::path& root) {
    counted = terrain_count_entry();
    if (!counted)
        return false;
    m_root = root;
    m_camera.set_enabled(true);
    if (!m_camera.prewarm(root))
        return false;
    if (!m_shadow)
        m_shadow =
            terrain_variant(root / "res/shaders/hiz_pyramid.comp",
                            "HIZ_CASCADES",
                            {.name = "shadow_pyramid",
                             .samples = {{"u_src", ViewDimension::Image2D, true, "u_src_level"},
                                         {"u_cascades", ViewDimension::Array2D, true}},
                             .images = {{ImageFormat::R32Float, Access::Write}},
                             .constants = {{"u_src_size", ValueType::Int2},
                                           {"u_dst_size", ValueType::Int2},
                                           {"u_copy", ValueType::Int}}});
    if (!m_cull)
        m_cull = terrain_variant(root / "res/shaders/instance_cull.comp",
                                 "TERRAIN_CULL",
                                 {.name = "terrain_cull",
                                  .samples = {{"u_depth", ViewDimension::Image2D}},
                                  .buffers = {{0, Access::ReadWrite, sizeof(TerrainCandidate)},
                                              {1, Access::Write, sizeof(TerrainStream::Command)},
                                              {2, Access::ReadWrite, count_bytes(1)}},
                                  .constants = {{"u_matrix", ValueType::Matrix4},
                                                {"u_count", ValueType::Uint},
                                                {"u_shadow", ValueType::Int},
                                                {"u_step", ValueType::Int}}});
    return m_shadow && m_cull;
}

void TerrainOcclusion::reset() {
    enabled = fresh = false;
    for (auto& item : history)
        item.valid = false;
}

void TerrainOcclusion::begin(const View& view) {
    fresh = false;
    enabled = view.resources && view.depth && view.width && view.height &&
              (view.cascades.empty() || view.cascades.size() == camera);
    if (!enabled) {
        reset();
        return;
    }
    m_view = view;
    layer = camera;
    m_matrix = view.projection * view.view;
    if (!view.cascades.empty()) {
        std::ranges::copy(view.cascades, m_lights.begin());
        m_view.cascades = m_lights;
    }
}

bool TerrainOcclusion::select_layer() {
    if (!enabled || !counted)
        return false;
    if (m_view.cascades.empty())
        return true;
    GLint index = -1;
    glGetFramebufferAttachmentParameteriv(
        GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER, &index);
    if (index < 0 || static_cast<std::size_t>(index) >= camera)
        return false;
    layer = static_cast<std::size_t>(index);
    m_matrix = m_lights[layer];
    return true;
}

bool TerrainOcclusion::build_shadow(PyramidHistory& target) {
    const auto width = m_view.width, height = m_view.height;
    const auto levels = Hiz::LevelCount(width, height);
    if (!target.shadow.handle() || target.extent != Hiz::Extent{width, height}) {
        if (!target.shadow.allocate({ImageFormat::R32Float, width, height, 1, levels},
                                    "shadow.pyramid"))
            return false;
        target.extent = {width, height};
    }
    const auto pyramid = target.shadow.handle();
    auto source = target.extent;
    for (u32 mip = 0; mip < levels; ++mip) {
        const auto dst = Hiz::LevelExtent(width, height, mip);
        const SampleView samples[]{{mip ? pyramid : TextureHandle{}, mip ? mip - 1 : 0},
                                   {mip ? TextureHandle{} : m_view.depth}};
        const StorageView images[]{{pyramid, mip, NextUse::Sample | NextUse::Storage}};
        const ComputeValue constants[]{glm::ivec2(source.width, source.height),
                                       glm::ivec2(dst.width, dst.height),
                                       mip ? 0 : static_cast<int>(layer + 1)};
        if (!dispatch({.program = m_shadow.handle(),
                       .x = (dst.width + 7) / 8,
                       .y = (dst.height + 7) / 8,
                       .resources = m_view.resources,
                       .samples = samples,
                       .images = images,
                       .constants = constants,
                       .exit = ComputeExit::UnbindAll}))
            return false;
        source = dst;
    }
    return true;
}

bool TerrainOcclusion::build() {
    auto& target = history[layer];
    target.valid = false;
    glBindSampler(0, 0);
    glBindSampler(1, 0);
    // Finish all previous texture reads before reusing the same pyramid.
    glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    const HizPyramidPass::Input input{m_view.depth, m_view.width, m_view.height, m_view.resources};
    if (layer == camera ? m_camera.execute(input, m_root) != HizPyramidPass::Status::Built
                        : !build_shadow(target))
        return false;
    target.frame = m_view.frame;
    target.resize = m_view.resize;
    target.eye = m_view.eye;
    target.forward = m_view.forward;
    target.extent = {m_view.width, m_view.height};
    target.matrix = m_matrix;
    target.valid = true;
    fresh = layer == camera;
    return true;
}

bool TerrainOcclusion::upload(std::span<const TerrainCandidate> items) {
    if (items.empty() || items.size() > TerrainStreamRing::kMaxCommands)
        return false;
    if (items.size() > m_capacity) {
        const auto capacity = std::bit_ceil(items.size());
        if (!candidates.allocate(capacity * sizeof(TerrainCandidate), "terrain.candidates") ||
            !commands.allocate(capacity * sizeof(TerrainStream::Command),
                               "terrain.compacted",
                               BufferUsage::Indirect) ||
            !counts.allocate(count_bytes(capacity), "terrain.counts", BufferUsage::Indirect))
            return false;
        m_capacity = capacity;
    }
    m_count = static_cast<u32>(items.size());
    return candidates.update(0, items.size_bytes(), items.data());
}

bool TerrainOcclusion::compact(TerrainCullStep step) {
    const auto& target = history[layer];
    const bool predict = step == TerrainCullStep::Predict;
    if (!target.valid || (predict && !target.consecutive(m_view)) ||
        (!predict && target.frame != m_view.frame))
        return false;
    const auto pyramid = layer == camera ? m_camera.pyramid_texture() : target.shadow.handle();
    const Mat4 matrix = step == TerrainCullStep::Far
                            ? m_view.projection * Mat4(glm::mat3(m_view.view))
                            : target.matrix;
    ComputeValue constants[]{
        matrix, m_count, static_cast<int>(layer != camera), static_cast<int>(step)};
    const SampleView samples[]{{pyramid}};
    constexpr auto args = NextUse::Indirect | NextUse::CopySource | NextUse::Storage;
    const BufferView buffers[]{{candidates.handle(), NextUse::Storage | NextUse::CopySource},
                               {commands.handle(), args},
                               {counts.handle(), args}};
    glBindSampler(0, 0);
    counts.clear();
    ComputeDispatch command{.program = m_cull.handle(),
                            .x = (m_count + 63) / 64,
                            .samples = samples,
                            .buffers = buffers,
                            .constants = constants,
                            .exit = ComputeExit::UnbindAll};
    if (!dispatch(command))
        return false;
    constants[3] = static_cast<int>(TerrainCullStep::Scatter);
    command.x = (m_count + 2047) / 2048;
    if (!dispatch(command))
        return false;
    m_commands = transitioned_buffer(commands.handle(),
                                     BufferUsage::Indirect,
                                     NextUse::Indirect,
                                     m_count * sizeof(TerrainStream::Command));
    m_counts = transitioned_buffer(
        counts.handle(), BufferUsage::Indirect, NextUse::Indirect, count_bytes(m_count));
    return m_commands && m_counts;
}

void TerrainOcclusion::issue(u32 first, u32 capacity, u32 bucket) const {
    submit_elements(counted, m_commands, m_counts, first, capacity, bucket);
}

bool TerrainOcclusion::begin_primitives() {
    if (!diagnostics || !enabled)
        return false;
    GLint active = 0;
    glGetQueryiv(GL_PRIMITIVES_GENERATED, GL_CURRENT_QUERY, &active);
    if (active)
        return false;
    const bool shadow = !m_view.cascades.empty();
    auto& ring = m_queries[shadow ? 1 : 0];
    auto& sample = ring[m_view.frame % ring.size()];
    if (!sample.id) {
        glCreateQueries(GL_PRIMITIVES_GENERATED, 1, &sample.id);
        if (!sample.id)
            return false;
        label_gl_object(GL_QUERY, sample.id, shadow ? "shadow.triangles" : "gbuffer.triangles");
    } else {
        GLint ready = GL_FALSE;
        glGetQueryObjectiv(sample.id, GL_QUERY_RESULT_AVAILABLE, &ready);
        if (!ready)
            return false;
        GLuint64 value = 0;
        glGetQueryObjectui64v(sample.id, GL_QUERY_RESULT_NO_WAIT, &value);
        LUMINUMBRA_CORE_INFO("Hi-Z enabled={} frame={} pass={} triangles={}",
                             counted != nullptr,
                             sample.frame,
                             shadow ? "shadow" : "gbuffer",
                             value);
    }
    sample.frame = m_view.frame;
    glBeginQuery(GL_PRIMITIVES_GENERATED, sample.id);
    return true;
}

bool TerrainOcclusion::submit_far(std::size_t count) noexcept try {
    if (!fresh || count > tiles.size())
        return false;
    TerrainBindings bindings;
    if (!upload(std::span(tiles).first(count)) || !compact(TerrainCullStep::Far))
        return false;
    bindings.finish();
    issue(0, static_cast<u32>(count), 0);
    return true;
} catch (const std::bad_alloc&) {
    // The pooled driver owns a complete fallback stream even under pressure.
    return false;
}

bool TerrainOcclusion::submit_visible(TerrainPool& pool,
                                      const TerrainStream::Submission& submission,
                                      std::span<const GLuint> arrays,
                                      GLuint origins) {
    if (!select_layer() || !history[layer].consecutive(m_view))
        return false;
    TerrainBindings bindings;
    chunks.resize(submission.commands.size());
    std::size_t first = 0;
    for (std::size_t b = 0; b < arrays.size(); ++b) {
        const auto count = submission.per_block_count[b];
        for (auto i = first; i < first + count; ++i) {
            auto& item = chunks[i];
            const auto& slice = pool.allocation(submission.residents[i].index);
            item.enclose(Vec3(submission.origins[i]), slice.minimum, slice.maximum);
            item.command = submission.commands[i];
            item.first = static_cast<u32>(first);
            item.bucket = static_cast<u32>(b);
        }
        first += count;
    }
    if (!upload(chunks) || !compact(TerrainCullStep::Predict))
        return false;
    const auto emit = [&] {
        u32 offset = 0;
        for (std::size_t b = 0; b < arrays.size(); ++b) {
            const auto count = static_cast<u32>(submission.per_block_count[b]);
            if (!count)
                continue;
            glBindVertexArray(arrays[b]);
            glBindVertexBuffer(1, origins, 0, sizeof(Vec4));
            issue(offset, count, static_cast<u32>(b));
            pool.mark_submitted(static_cast<u32>(b));
            offset += count;
        }
    };
    bindings.restore();
    emit();
    // No stale prediction can remove a draw. If rebuilding or confirming
    // fails, the original validated MDI stream covers the entire bucket.
    if (!build() || !compact(TerrainCullStep::Confirm))
        return false;
    bindings.finish();
    emit();
    return true;
}

void TerrainOcclusion::seed() {
    // Cold start or failed prediction. Seed history from a complete draw.
    if (select_layer()) {
        const TerrainBindings bindings;
        build();
    }
}
} // namespace Gl

bool TerrainStream::prewarm_occlusion(const std::filesystem::path& root, bool enabled) {
    if (m_occlusion)
        return m_occlusion->available();
    const bool diagnostics = Core::ReadEnvironment("LUMIN_HIZ_STATS") == "1";
    if (!enabled && !diagnostics)
        return false;
    auto pass = std::make_unique<Gl::TerrainOcclusion>();
    pass->diagnostics = diagnostics;
    const bool ready = enabled && pass->prepare(root);
    if (!ready) {
        if (!diagnostics)
            return false;
        pass->counted = nullptr;
    }
    m_occlusion = std::move(pass);
    return ready;
}

TerrainStream::PrimitiveScope::PrimitiveScope(TerrainStream& stream)
    : m_active(stream.m_occlusion && stream.m_occlusion->begin_primitives()) {}

TerrainStream::PrimitiveScope::~PrimitiveScope() {
    if (m_active)
        glEndQuery(GL_PRIMITIVES_GENERATED);
}

void TerrainStream::begin_occlusion(const OcclusionView& view) {
    if (m_occlusion)
        m_occlusion->begin(view);
}

void TerrainStream::reset_occlusion() {
    if (m_occlusion)
        m_occlusion->reset();
}

TerrainStream::FarScope::FarScope(TerrainStream& stream) {
    if (stream.m_occlusion)
        stream.m_occlusion->bind_far();
}

TerrainStream::FarScope::~FarScope() {
    Gl::TerrainOcclusion::ladder = nullptr;
}

} // namespace Rhi
namespace {
FarWorldDiagnosticDraw*& ActiveDiagnosticDraw() {
    static thread_local FarWorldDiagnosticDraw* draw = nullptr;
    return draw;
}

// g_buffer.frag reads the same VBO through a scalar std430 array.
static_assert(sizeof(FarTileVertex) == 3 * sizeof(std::uint32_t));
static_assert(offsetof(FarTileVertex, position) == 0);
static_assert(sizeof(Vec3) == 3 * sizeof(float));
static_assert(std::is_same_v<GLuint, std::uint32_t>);
static_assert(std::numeric_limits<GLsizeiptr>::max() == std::numeric_limits<std::intptr_t>::max());
static_assert(std::numeric_limits<GLsizei>::max() == std::numeric_limits<std::int32_t>::max());
static_assert(std::numeric_limits<GLint64>::max() == std::numeric_limits<std::int64_t>::max());

// Only standalone draws outside a renderer-owned pass have to discover and
// restore arbitrary caller bindings. Both storage layouts share this snapshot.
struct StandaloneTileBindings {
    struct Binding {
        GLint buffer = 0;
        GLint64 start = 0, size = 0;
    };
    GLint generic = 0;
    std::array<Binding, 2> saved{};

    StandaloneTileBindings() noexcept {
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
        for (GLuint i = 0; i < saved.size(); ++i) {
            glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 5 + i, &saved[i].buffer);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 5 + i, &saved[i].start);
            glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 5 + i, &saved[i].size);
        }
    }

    void Restore() const noexcept {
        for (GLuint i = 0; i < saved.size(); ++i) {
            if (saved[i].buffer && saved[i].size > 0)
                glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                                  5 + i,
                                  static_cast<GLuint>(saved[i].buffer),
                                  static_cast<GLintptr>(saved[i].start),
                                  static_cast<GLsizeiptr>(saved[i].size));
            else
                glBindBufferBase(
                    GL_SHADER_STORAGE_BUFFER, 5 + i, static_cast<GLuint>(saved[i].buffer));
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(generic));
    }
};
} // namespace

void FarVolumeGlDriver::CreateFarDrawRecords(TilePool& created) noexcept {
    // Failure disables only this optional route; ordinary pooled draws survive.
    if (!pool_config_.allow_base_instance || !glDrawElementsInstancedBaseVertexBaseInstance ||
        !glVertexArrayBindingDivisor || !glBindBufferBase || !glMultiDrawElementsIndirect ||
        (!GLAD_GL_VERSION_4_3 &&
         glfwExtensionSupported("GL_ARB_multi_draw_indirect") != GLFW_TRUE)) {
        return;
    }
    static_assert(kFarDrawRecordCapacity <= std::numeric_limits<std::uint32_t>::max());
    static_assert(kFarDrawRecordCapacity <=
                  static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
                      sizeof(FarDrawRecord));
    constexpr auto record_bytes =
        static_cast<GLsizeiptr>(kFarDrawRecordCapacity * sizeof(FarDrawRecord));
    static_assert(kFarDrawRecordCapacity <=
                  static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
                      sizeof(TilePool::DrawElementsIndirectCommand));
    constexpr auto command_bytes = static_cast<GLsizeiptr>(
        kFarDrawRecordCapacity * sizeof(TilePool::DrawElementsIndirectCommand));
    constexpr auto instance_bytes =
        static_cast<GLsizeiptr>(kFarDrawRecordCapacity * sizeof(std::uint32_t));
    std::array<std::uint32_t, kFarDrawRecordCapacity> indices{};
    for (std::size_t i = 0; i < indices.size(); ++i) {
        indices[i] = static_cast<std::uint32_t>(i);
    }
    const auto refuse = [&] {
        created.DeleteRecordObjects();
        for (unsigned drained = 0; drained < kMaxDrainedGlErrors && HasError(); ++drained) {}
    };
    glCreateBuffers(1, &created.record_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created.record_buffer, "far_volume_gl_backend.created.record_buffer");
    glCreateBuffers(1, &created.instance_index_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created.instance_index_buffer, "far_volume_gl_backend.created.instance_indices");
    glCreateBuffers(1, &created.command_buffer);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, created.command_buffer, "far_volume_gl_backend.created.command_buffer");
    if (HasError() || !created.record_buffer || !created.instance_index_buffer ||
        !created.command_buffer) {
        refuse();
        return;
    }
    glNamedBufferStorage(created.record_buffer, record_bytes, nullptr, GL_DYNAMIC_STORAGE_BIT);
    glNamedBufferStorage(created.instance_index_buffer, instance_bytes, indices.data(), 0);
    glNamedBufferStorage(created.command_buffer, command_bytes, nullptr, GL_DYNAMIC_STORAGE_BIT);
    GLint64 record_size = 0, instance_size = 0, command_size = 0;
    glGetNamedBufferParameteri64v(created.command_buffer, GL_BUFFER_SIZE, &command_size);
    glGetNamedBufferParameteri64v(created.record_buffer, GL_BUFFER_SIZE, &record_size);
    glGetNamedBufferParameteri64v(created.instance_index_buffer, GL_BUFFER_SIZE, &instance_size);
    if (HasError() || record_size != record_bytes || instance_size != instance_bytes ||
        command_size != command_bytes) {
        refuse();
        return;
    }
    constexpr GLuint binding = 1;
    glVertexArrayVertexBuffer(
        created.vao, binding, created.instance_index_buffer, 0, sizeof(std::uint32_t));
    glVertexArrayAttribIFormat(created.vao, kFarDrawRecordAttribute, 1, GL_UNSIGNED_INT, 0);
    glVertexArrayAttribBinding(created.vao, kFarDrawRecordAttribute, binding);
    glVertexArrayBindingDivisor(created.vao, binding, 1);
    glEnableVertexArrayAttrib(created.vao, kFarDrawRecordAttribute);
    if (HasError()) {
        refuse();
    }
}

bool FarVolumeGlDriver::FarDrawRecordsAvailable() const noexcept {
    return ValidContext() && pool_ && pool_->record_buffer && pool_->instance_index_buffer &&
           pool_->command_buffer;
}

bool FarVolumeGlDriver::BeginFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || GBufferDiagnosticCapture::Current()) {
        return false;
    }
    pool_->command_count = 0;
    pool_->uploaded_commands = 0;
    pool_->staged_count = 0;
    pool_->uploaded_count = 0;
    if (!PerformanceLevers().Enabled(PerfLever::FarCommandReuse))
        pool_->resident_records = pool_->resident_commands = 0;
    pool_->staging = true;
    return true;
}

bool FarVolumeGlDriver::AppendFarDrawRecord(const FarVolumePoolSlot& slot,
                                            const FarDrawRecordValues& values,
                                            std::int32_t index_count,
                                            std::uint32_t& record_index) noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || !pool_->staging ||
        pool_->staged_count >= kFarDrawRecordCapacity) {
        return false;
    }
    const auto index = static_cast<std::uint32_t>(pool_->staged_count);
    TilePool::DrawElementsIndirectCommand command;
    if (!pool_->geometry.BuildCommand(slot, index_count, index, command))
        return false;
    const FarDrawRecord record{
        .relative_origin = values.relative_origin,
        .arrival_eligible = values.arrival_eligible,
        .world_origin = values.world_origin,
        .vertex_word_base = static_cast<std::uint32_t>(slot.vertex_offset / sizeof(std::uint32_t)),
        .origin_chunk = values.origin_chunk,
        .index_base = command.first_index,
        .origin_remainder = values.origin_remainder,
        .reserved = 0,
        .child_local_y_spans = values.child_local_y_spans,
        .tier_values = values.tier_values};
    // Compare exact std430 bytes (including signed zero). Camera motion can
    // change every origin while the ordered index ranges stay identical.
    if (index >= pool_->resident_records ||
        std::memcmp(&pool_->records[index], &record, sizeof(record)) != 0) {
        pool_->resident_records = std::min(pool_->resident_records, pool_->staged_count);
        pool_->records[index] = record;
    }
    if (index >= pool_->resident_commands || pool_->commands[index] != command) {
        pool_->resident_commands = std::min(pool_->resident_commands, pool_->staged_count);
        pool_->commands[index] = command;
    }
    if (auto* cull = Rhi::Gl::TerrainOcclusion::ladder) {
        auto& tile = cull->tiles[index];
        tile = {};
        tile.radius.w = 0.f;
        tile.command = {command.count,
                        command.instance_count,
                        command.first_index,
                        static_cast<u32>(command.base_vertex),
                        command.base_instance};
        // A positive ray bias moves depth away from the camera. Missing
        // bounds or a bias towards the camera cannot prove occlusion.
        if (values.bounds && record.tier_values[3] >= 0.f) {
            const auto& o = record.relative_origin;
            tile.enclose({o[0], o[1], o[2]}, values.bounds->min, values.bounds->max);
        }
    }
    ++pool_->staged_count;
    pool_->command_count = pool_->staged_count;
    pool_->uploaded_count = 0;
    pool_->uploaded_commands = 0;
    record_index = index;
    return true;
}

bool FarVolumeGlDriver::UploadFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || record_pass_bound_ || !pool_->staging ||
        (pool_->command_count != 0 && pool_->command_count != pool_->staged_count)) {
        return false;
    }
    pool_->uploaded_count = 0;
    pool_->uploaded_commands = 0;
    // Reusing an unchanged prefix issues no GL calls. The batch still checks
    // binding errors once immediately before submitting its indirect commands.
    const bool records_dirty = pool_->staged_count > pool_->resident_records;
    const bool commands_dirty = pool_->command_count > pool_->resident_commands;
    if ((records_dirty || commands_dirty) && HasError())
        return false;
    if (records_dirty) {
        glNamedBufferSubData(pool_->record_buffer,
                             0,
                             static_cast<GLsizeiptr>(pool_->staged_count * sizeof(FarDrawRecord)),
                             pool_->records.data());
    }
    if (commands_dirty) {
        const auto bytes = pool_->command_count * sizeof(TilePool::DrawElementsIndirectCommand);
        glNamedBufferSubData(
            pool_->command_buffer, 0, static_cast<GLsizeiptr>(bytes), pool_->commands.data());
    }
    if ((records_dirty || commands_dirty) && HasError())
        return false;
    pool_->resident_records = pool_->staged_count;
    pool_->resident_commands = pool_->command_count;
    pool_->uploaded_count = pool_->staged_count;
    pool_->uploaded_commands = pool_->command_count;
    return true;
}

bool FarVolumeGlDriver::BindFarDrawRecordPass() noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || record_pass_bound_ ||
        pool_->uploaded_count == 0 || GBufferDiagnosticCapture::Current()) {
        return false;
    }
    auto& binding = saved_record_binding_;
    GLint64 start = 0, size = 0;
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, kFarDrawRecordBinding, &binding.buffer);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, kFarDrawRecordBinding, &start);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, kFarDrawRecordBinding, &size);
    glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &saved_indirect_buffer_);
    binding.start = start;
    binding.size = size;
    record_pass_bound_ = true;
    glBindBuffer(GL_DRAW_INDIRECT_BUFFER, pool_->command_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kFarDrawRecordBinding, pool_->record_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, pool_->vertex_buffer);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, pool_->index_buffer);
    glBindVertexArray(pool_->vao);
    return true;
}

bool FarVolumeGlDriver::DrawOwnedFarDrawRecords() noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || !record_pass_bound_ ||
        GBufferDiagnosticCapture::Current() || pool_->uploaded_commands == 0 ||
        pool_->uploaded_commands != pool_->staged_count || draw_since_error_read_) {
        return false;
    }
    if (HasError()) {
        return false;
    }
    auto* cull = Rhi::Gl::TerrainOcclusion::ladder;
    if (!cull || !cull->submit_far(pool_->uploaded_commands))
        AttributedGl::Submit(glMultiDrawElementsIndirect,
                             static_cast<GLenum>(GL_TRIANGLES),
                             static_cast<GLenum>(GL_UNSIGNED_INT),
                             nullptr,
                             static_cast<GLsizei>(pool_->uploaded_commands),
                             GLsizei{0});
    draw_since_error_read_ = true;
    return true;
}

bool FarVolumeGlDriver::DrawOwnedPooledTileRecord(const FarVolumePoolSlot& slot,
                                                  std::int32_t index_count,
                                                  std::uint32_t record_index) noexcept {
    if (!FarDrawRecordsAvailable() || !ownership_bound_ || !record_pass_bound_ ||
        GBufferDiagnosticCapture::Current() || record_index >= pool_->uploaded_count ||
        !ValidPoolSlot(slot, index_count)) {
        return false;
    }
    const auto& record = pool_->records[record_index];
    if (record.vertex_word_base != slot.vertex_offset / sizeof(std::uint32_t) ||
        record.index_base != slot.index_offset / sizeof(std::uint32_t)) {
        return false;
    }
    AttributedGl::Submit(
        glDrawElementsInstancedBaseVertexBaseInstance,
        static_cast<GLenum>(GL_TRIANGLES),
        static_cast<GLsizei>(index_count),
        static_cast<GLenum>(GL_UNSIGNED_INT),
        reinterpret_cast<const void*>(static_cast<std::uintptr_t>(slot.index_offset)),
        GLsizei{1},
        static_cast<GLint>(slot.base_vertex),
        static_cast<GLuint>(record_index));
    draw_since_error_read_ = true;
    return true;
}

bool FarVolumeGlDriver::ValidPoolSlot(const FarVolumePoolSlot& slot,
                                      std::int32_t index_count) const noexcept {
    return pool_ && pool_->geometry.Valid(slot, index_count);
}
bool FarVolumeGlDriver::BindLiveOwnership(std::span<const FarWorldLiveCell> cells) noexcept {
    if (!ValidContext() || ownership_bound_ || cells.size() > kFarWorldLiveCellLimit ||
        !glCreateBuffers || !glNamedBufferData || !glNamedBufferSubData ||
        !glGetNamedBufferParameteri64v || !glGetIntegerv || !glGetIntegeri_v ||
        !glGetInteger64i_v || !glBindBufferBase || !glBindBufferRange || !glIsEnabled ||
        !glGetBooleanv || !glGetDoublev || !glEnable || !glDisable || !glDepthFunc ||
        !glDepthMask || !glDepthRange || !glPolygonMode || !glClipControl || HasError())
        return false;
    if (!ownership_buffer_) {
        glCreateBuffers(1, &ownership_buffer_);
        Luminumbra::Rendering::PassGl::label_gl_object(
            GL_BUFFER, ownership_buffer_, "far_volume_gl_backend.ownership_buffer_");
        if (!ownership_buffer_ || HasError()) {
            ReleaseLiveOwnership();
            return false;
        }
        glNamedBufferData(ownership_buffer_,
                          static_cast<GLsizeiptr>(kFarWorldOwnershipGpuBytes),
                          nullptr,
                          GL_DYNAMIC_DRAW);
        GLint64 actual = 0;
        glGetNamedBufferParameteri64v(ownership_buffer_, GL_BUFFER_SIZE, &actual);
        if (HasError() || actual != static_cast<GLint64>(kFarWorldOwnershipGpuBytes)) {
            ReleaseLiveOwnership();
            return false;
        }
    }
    if (!cells.empty())
        glNamedBufferSubData(
            ownership_buffer_, 0, static_cast<GLsizeiptr>(cells.size_bytes()), cells.data());
    if (HasError())
        return false;
    // Binding 7 is reserved for this synchronous terrain submission. Preserve
    // the indexed range and generic target independently on every exit path.
    glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &saved_ssbo_);
    glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 7, &saved_indexed_ssbo_);
    GLint64 start = 0, size = 0;
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 7, &start);
    glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 7, &size);
    saved_ssbo_start_ = static_cast<std::int64_t>(start);
    saved_ssbo_size_ = static_cast<std::int64_t>(size);
    saved_clip_enabled_ = glIsEnabled(GL_CLIP_DISTANCE0) == GL_TRUE;
    saved_depth_enabled_ = glIsEnabled(GL_DEPTH_TEST) == GL_TRUE;
    GLboolean depth_mask = GL_FALSE;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
    saved_depth_mask_ = depth_mask == GL_TRUE;
    glGetIntegerv(GL_DEPTH_FUNC, &saved_depth_func_);
    glGetDoublev(GL_DEPTH_RANGE, saved_depth_range_);
    saved_offset_fill_ = glIsEnabled(GL_POLYGON_OFFSET_FILL) == GL_TRUE;
    saved_offset_line_ = glIsEnabled(GL_POLYGON_OFFSET_LINE) == GL_TRUE;
    saved_offset_point_ = glIsEnabled(GL_POLYGON_OFFSET_POINT) == GL_TRUE;
    glGetIntegerv(GL_CLIP_ORIGIN, &saved_clip_origin_);
    glGetIntegerv(GL_CLIP_DEPTH_MODE, &saved_clip_mode_);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao_);
    for (GLuint i = 0; i < 2; ++i) {
        auto& binding = saved_tile_bindings_[i];
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 5 + i, &binding.buffer);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_START, 5 + i, &start);
        glGetInteger64i_v(GL_SHADER_STORAGE_BUFFER_SIZE, 5 + i, &size);
        binding.start = static_cast<std::int64_t>(start);
        binding.size = static_cast<std::int64_t>(size);
    }
    if (HasError())
        return false;
    ownership_bound_ = true;
    draw_since_error_read_ = false;
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, ownership_buffer_);
    glEnable(GL_CLIP_DISTANCE0);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    glDepthRange(0.0, 1.0);
    // Only the specified ray offset applies; inherited legacy polygon offset
    // must not add another bias to these draws.
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_POLYGON_OFFSET_LINE);
    glDisable(GL_POLYGON_OFFSET_POINT);
    if (!HasError())
        return true;
    UnbindLiveOwnership();
    return false;
}
void FarVolumeGlDriver::UnbindLiveOwnership() noexcept {
    if (!ownership_bound_)
        return;
    if (!ValidContext())
        std::terminate();
    if (saved_indexed_ssbo_ && saved_ssbo_size_ > 0)
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                          7,
                          static_cast<GLuint>(saved_indexed_ssbo_),
                          static_cast<GLintptr>(saved_ssbo_start_),
                          static_cast<GLsizeiptr>(saved_ssbo_size_));
    else
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, static_cast<GLuint>(saved_indexed_ssbo_));
    for (GLuint i = 0; i < 2; ++i) {
        const auto& binding = saved_tile_bindings_[i];
        if (binding.buffer && binding.size > 0)
            glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                              5 + i,
                              static_cast<GLuint>(binding.buffer),
                              static_cast<GLintptr>(binding.start),
                              static_cast<GLsizeiptr>(binding.size));
        else
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5 + i, static_cast<GLuint>(binding.buffer));
    }
    if (record_pass_bound_) {
        const auto& binding = saved_record_binding_;
        if (binding.buffer && binding.size > 0) {
            glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                              kFarDrawRecordBinding,
                              static_cast<GLuint>(binding.buffer),
                              static_cast<GLintptr>(binding.start),
                              static_cast<GLsizeiptr>(binding.size));
        } else {
            glBindBufferBase(GL_SHADER_STORAGE_BUFFER,
                             kFarDrawRecordBinding,
                             static_cast<GLuint>(binding.buffer));
        }
        glBindBuffer(GL_DRAW_INDIRECT_BUFFER, static_cast<GLuint>(saved_indirect_buffer_));
        record_pass_bound_ = false;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(saved_ssbo_));
    glBindVertexArray(static_cast<GLuint>(saved_vao_));
    const auto restore_enable = [](GLenum capability, bool enabled) {
        if (enabled)
            glEnable(capability);
        else
            glDisable(capability);
    };
    restore_enable(GL_CLIP_DISTANCE0, saved_clip_enabled_);
    restore_enable(GL_DEPTH_TEST, saved_depth_enabled_);
    restore_enable(GL_POLYGON_OFFSET_FILL, saved_offset_fill_);
    restore_enable(GL_POLYGON_OFFSET_LINE, saved_offset_line_);
    restore_enable(GL_POLYGON_OFFSET_POINT, saved_offset_point_);
    glDepthFunc(static_cast<GLenum>(saved_depth_func_));
    glDepthMask(saved_depth_mask_ ? GL_TRUE : GL_FALSE);
    glDepthRange(saved_depth_range_[0], saved_depth_range_[1]);
    glClipControl(static_cast<GLenum>(saved_clip_origin_), static_cast<GLenum>(saved_clip_mode_));
    ownership_bound_ = false;
    draw_since_error_read_ = false;
    // Count pending draw and restoration errors; each read clears one flag.
    // The bound prevents a lost context from keeping this drain running.
    for (unsigned drained = 0; drained < kMaxDrainedGlErrors && HasError(); ++drained) {
        ++drained_errors_;
    }
    if (drained_errors_) {
        if (auto* capture = GBufferDiagnosticCapture::Current();
            capture && capture->deferred_attached())
            capture->abort();
    }
}
std::uint32_t FarVolumeGlDriver::TakeDrainedErrorCount() noexcept {
    return std::exchange(drained_errors_, 0);
}
void FarVolumeGlDriver::ReleaseLiveOwnership() noexcept {
    UnbindLiveOwnership();
    if (!ownership_buffer_)
        return;
    if (!ValidContext())
        std::terminate();
    glDeleteBuffers(1, &ownership_buffer_);
    ownership_buffer_ = 0;
}

FarWorldDiagnosticDraw::FarWorldDiagnosticDraw(GBufferDiagnosticCapture* capture,
                                               const Shader* variant) noexcept
    : capture_(capture)
    , variant_(variant)
    , previous_(ActiveDiagnosticDraw()) {
    ActiveDiagnosticDraw() = this;
}

FarWorldDiagnosticDraw::~FarWorldDiagnosticDraw() {
    ActiveDiagnosticDraw() = previous_;
}

void FarWorldDiagnosticDraw::prepare(const FarWorldDrawCommand& command) noexcept {
    prepared_ = capture_ && capture_->deferred_attached();
    command_ = command;
}

bool FarWorldDiagnosticDraw::Write(std::int32_t index_count) noexcept {
    auto* capture = GBufferDiagnosticCapture::Current();
    if (!capture || !capture->deferred_attached()) {
        return true;
    }
    try {
        auto* draw = ActiveDiagnosticDraw();
        if (!draw || draw->capture_ != capture) {
            capture->unsupported("ladder_backend_identity_unavailable",
                                 0,
                                 DiagnosticOwnership::LadderFar,
                                 DiagnosticPass::GBuffer);
            return false;
        }
        const auto& command = draw->command_;
        const auto& identity = command.diagnostic_identity;
        const bool prepared = std::exchange(draw->prepared_, false);
        if (!prepared || index_count != command.index_count || index_count <= 0 ||
            identity.key.tier < 1 || identity.key.tier > World::kFarTierCount ||
            command.diagnostic_span[0] >= command.diagnostic_span[1]) {
            capture->unsupported("ladder_backend_identity_unavailable",
                                 0,
                                 DiagnosticOwnership::LadderFar,
                                 DiagnosticPass::GBuffer);
            return false;
        }
        // Fixed numeric fields keep the generated key below 512 bytes.
        const std::string mesh_key = "ladder/" + std::to_string(identity.key.tier) + "/" +
                                     std::to_string(identity.key.tx) + "/" +
                                     std::to_string(identity.key.tz) + "/epoch/" +
                                     std::to_string(identity.world_epoch) + "/content/" +
                                     std::to_string(identity.content_hash) + "/caves/" +
                                     std::to_string(identity.cave_policy) + "/bake/" +
                                     std::to_string(identity.bake_generation) + "/span/" +
                                     std::to_string(identity.span_generation) + "/" +
                                     std::to_string(command.diagnostic_span[0]) + "/" +
                                     std::to_string(command.diagnostic_span[1]);
        const DiagnosticSubmission submission{.mesh_path = {},
                                              .shader_variant = "g_buffer_ladder_far",
                                              .chunk = command.origin_chunk,
                                              .lod = identity.key.tier,
                                              .ownership = DiagnosticOwnership::LadderFar,
                                              .pass = DiagnosticPass::GBuffer,
                                              .provenance = command.diagnostic_water_indices == 0
                                                                ? DiagnosticProvenance::Sdf
                                                                : DiagnosticProvenance::Unknown,
                                              .generated_mesh = mesh_key};
        if (draw->variant_)
            capture->write(*draw->variant_, submission);
        else
            capture->write_current(submission);
        return true;
    } catch (...) {
        capture->abort();
        return false;
    }
}

bool FarVolumeGlDriver::SubmissionStateOwned() const noexcept {
    return ownership_bound_;
}

bool FarVolumeGlDriver::DrawOwnedTile(std::uint32_t vao,
                                      std::uint32_t vbo,
                                      std::uint32_t ebo,
                                      std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (!ownership_bound_ || index_count <= 0 || !vao || !vbo || !ebo || !ValidContext() ||
        !glBindVertexArray || !glBindBufferBase)
        return false;
    glBindVertexArray(vao);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, vbo);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, ebo);
    bool success = true;
    if (diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        // Per-tile-buffer draws own their buffers with zero offsets and base vertex.
        // Pooled tiles use DrawOwnedPooledTile/DrawPooledTile with an index byte
        // offset and base vertex; SSBO ranges preserve tile-local addressing.
        Luminumbra::Rendering::AttributedGl::Submit(glDrawElements,
                                                    static_cast<GLenum>(GL_TRIANGLES),
                                                    static_cast<GLsizei>(index_count),
                                                    static_cast<GLenum>(GL_UNSIGNED_INT),
                                                    nullptr);
        draw_since_error_read_ = true;
    }
    diagnostic.submitted = success;
    return diagnostic.submitted;
}

bool FarVolumeGlDriver::DrawIndexed(std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (index_count <= 0 || !ValidContext() || !glGetVertexAttribiv || !glGetIntegeri_v ||
        !glGetInteger64i_v || !glBindBufferBase || !glBindBufferRange)
        return false;
    // The fragment shader checks exact constant axes using the source triangle.
    // Alias this VAO's stores at SSBO bindings 5/6 for this draw only. Preserve
    // indexed ranges and the generic binding independently, as for ownership.
    GLint vertex_buffer = 0, index_buffer = 0;
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &vertex_buffer);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &index_buffer);
    const StandaloneTileBindings bindings;
    if (HasError() || !vertex_buffer || !index_buffer)
        return false;
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, static_cast<GLuint>(vertex_buffer));
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, static_cast<GLuint>(index_buffer));
    bool success = !HasError();
    if (success && diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        // Per-tile-buffer draws own their buffers with zero offsets and base vertex.
        // Pooled tiles use DrawOwnedPooledTile/DrawPooledTile with an index byte
        // offset and base vertex; SSBO ranges preserve tile-local addressing.
        Luminumbra::Rendering::AttributedGl::Submit(glDrawElements,
                                                    static_cast<GLenum>(GL_TRIANGLES),
                                                    static_cast<GLsizei>(index_count),
                                                    static_cast<GLenum>(GL_UNSIGNED_INT),
                                                    nullptr);
        success = !HasError();
    }
    bindings.Restore();
    const bool restored = !HasError();
    diagnostic.submitted = success && restored;
    return diagnostic.submitted;
}
bool FarVolumeGlDriver::DrawOwnedPooledTile(const FarVolumePoolSlot& slot,
                                            std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (!ownership_bound_ || index_count <= 0 || !pool_ || !slot.valid() ||
        !ValidPoolSlot(slot, index_count) || !ValidContext() || !glBindVertexArray ||
        !glBindBufferRange || !glDrawElementsBaseVertex)
        return false;
    glBindVertexArray(pool_->vao);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      5,
                      pool_->vertex_buffer,
                      static_cast<GLintptr>(slot.vertex_offset),
                      static_cast<GLsizeiptr>(slot.vertex_bytes));
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      6,
                      pool_->index_buffer,
                      static_cast<GLintptr>(slot.index_offset),
                      static_cast<GLsizeiptr>(slot.index_bytes));
    bool success = true;
    if (diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        Luminumbra::Rendering::AttributedGl::Submit(
            glDrawElementsBaseVertex,
            static_cast<GLenum>(GL_TRIANGLES),
            static_cast<GLsizei>(index_count),
            static_cast<GLenum>(GL_UNSIGNED_INT),
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(slot.index_offset)),
            static_cast<GLint>(slot.base_vertex));
        draw_since_error_read_ = true;
    }
    diagnostic.submitted = success;
    return diagnostic.submitted;
}

bool FarVolumeGlDriver::DrawPooledTile(const FarVolumePoolSlot& slot,
                                       std::int32_t index_count) noexcept {
    struct DiagnosticDrawResult {
        GBufferDiagnosticCapture* capture;
        bool submitted = false;
        ~DiagnosticDrawResult() {
            if (!submitted && capture && capture->deferred_attached()) {
                capture->abort();
            }
        }
    } diagnostic{GBufferDiagnosticCapture::Current()};
    if (index_count <= 0 || !ValidContext() || !ValidPoolSlot(slot, index_count) ||
        !glBindVertexArray || !glBindBufferRange || !glBindBufferBase || !glBindBuffer ||
        !glDrawElementsBaseVertex || !glGetIntegerv || !glGetIntegeri_v || !glGetInteger64i_v)
        return false;
    if (HasError())
        return false;
    GLint saved_vao = 0;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &saved_vao);
    const StandaloneTileBindings bindings;
    if (HasError())
        return false;
    glBindVertexArray(pool_->vao);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      5,
                      pool_->vertex_buffer,
                      static_cast<GLintptr>(slot.vertex_offset),
                      static_cast<GLsizeiptr>(slot.vertex_bytes));
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER,
                      6,
                      pool_->index_buffer,
                      static_cast<GLintptr>(slot.index_offset),
                      static_cast<GLsizeiptr>(slot.index_bytes));
    bool success = !HasError();
    if (success && diagnostic.capture) {
        success = FarWorldDiagnosticDraw::Write(index_count);
    }
    if (success) {
        Luminumbra::Rendering::AttributedGl::Submit(
            glDrawElementsBaseVertex,
            static_cast<GLenum>(GL_TRIANGLES),
            static_cast<GLsizei>(index_count),
            static_cast<GLenum>(GL_UNSIGNED_INT),
            reinterpret_cast<const void*>(static_cast<std::uintptr_t>(slot.index_offset)),
            static_cast<GLint>(slot.base_vertex));
        success = !HasError();
    }
    bindings.Restore();
    glBindVertexArray(static_cast<GLuint>(saved_vao));
    const bool restored = !HasError();
    diagnostic.submitted = success && restored;
    return diagnostic.submitted;
}

namespace Rhi {
std::unique_ptr<FarVolumeGpuDriver> make_far_volume_driver() {
    return std::make_unique<FarVolumeGlDriver>();
}

// Other devices keep no state between draws.
static bool draws_with_opengl() {
    return current_device().capabilities().backend == Backend::Gl;
}

FarRegionPass::FarRegionPass(ProgramHandle program, float inner_radius)
    : program_(program) {
    set_uniform(program_, "u_farClipInnerRadius", inner_radius);
    if (!draws_with_opengl())
        return;
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-2.0f, -4.0f);
    glEnable(GL_CLIP_DISTANCE0);
}

FarRegionPass::~FarRegionPass() {
    if (draws_with_opengl()) {
        glBindVertexArray(0);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(0.0f, 0.0f);
        glDisable(GL_CLIP_DISTANCE0);
    }
    set_uniform(program_, "u_farClipInnerRadius", 0.0f);
    set_uniform(program_, "u_farClipNearRadius", 0.0f);
    set_uniform(program_, "u_farClipFarRadius", 0.0f);
    set_uniform(program_, "u_farPreviewInnerRadius", 0.0f);
}

namespace {
// Another backend records the draw. The identity goes to its parameter receiver.
void record_region(ProgramHandle program,
                   const FarRegionMesh& mesh,
                   u32 count,
                   const FarRegionDraw& command) {
    command.identity(program);
    if (const auto* region = region_mesh(mesh))
        (void)current_device().graphics().draw_region(*region, count);
}
} // namespace

void FarRegionPass::draw(const FarRegionMesh& mesh, u32 count, FarRegionDraw command) const {
    if (!draws_with_opengl())
        return record_region(program_, mesh, count, command);
    bind_far_region(mesh);
    command.identity(program_);
    AttributedGl::Submit(glDrawElements,
                         GLenum{GL_TRIANGLES},
                         static_cast<GLsizei>(count),
                         GLenum{GL_UNSIGNED_INT},
                         nullptr);
}

namespace {
// A program made for another device has no OpenGL name. Its parameters go to the receiver.
bool reachable(ProgramHandle program) noexcept {
    return has_uniform_receiver() || Gl::program_name(program) != 0;
}
// OpenGL uses the cached location, so a tile costs no lookup.
template<class T>
void send(ProgramHandle handle, std::string_view name, GLint location, const T& value) noexcept {
    if (has_uniform_receiver()) {
        set_uniform(handle, name, value);
        return;
    }
    const auto program = Gl::program_name(handle);
    if constexpr (std::is_same_v<T, int>)
        glProgramUniform1i(program, location, value);
    else if constexpr (std::is_same_v<T, float>)
        glProgramUniform1f(program, location, value);
    else if constexpr (std::is_same_v<T, glm::vec3>)
        glProgramUniform3fv(program, location, 1, glm::value_ptr(value));
    else if constexpr (std::is_same_v<T, glm::ivec3>)
        glProgramUniform3iv(program, location, 1, glm::value_ptr(value));
    else
        glProgramUniform2fv(
            program, location, static_cast<GLsizei>(value.size()), glm::value_ptr(value.front()));
}
} // namespace

void FarParameters::CacheLocations(ProgramHandle handle) noexcept {
    *this = {};
    program_ = handle;
    const auto program = Gl::program_name(handle);
    if (!program)
        return;
    records_ = glGetUniformLocation(program, "u_farUseRecords");
    using_records_ = false;
    ladder_ = glGetUniformLocation(program, "u_farWorldLadder");
    bias_ = glGetUniformLocation(program, "u_farRayBiasMeters");
    near_ = glGetUniformLocation(program, "u_farClipNearRadius");
    far_ = glGetUniformLocation(program, "u_farClipFarRadius");
    instance_ = glGetUniformLocation(program, "u_useInstanceOrigin");
    outer_ = glGetUniformLocation(program, "u_farOuterRadius");
    edge_ = glGetUniformLocation(program, "u_farTileEdge");
    arrival_ = glGetUniformLocation(program, "u_farArrivalEligible");
    finer_outer_ = glGetUniformLocation(program, "u_farFinerOuterRadius");
    children_ = glGetUniformLocation(program, "u_farChildY[0]");
    chunk_ = glGetUniformLocation(program, "u_farOriginChunk");
    remainder_ = glGetUniformLocation(program, "u_farOriginRemainder");
    count_ = glGetUniformLocation(program, "u_farLiveCellCount");
    relative_ = glGetUniformLocation(program, "u_farRelativeOrigin");
    world_ = glGetUniformLocation(program, "u_farWorldOrigin");
}
void FarParameters::Reset() noexcept {
    if (!reachable(program_))
        return;
    send(program_, "u_farUseRecords", records_, 0);
    using_records_ = false;
    send(program_, "u_farWorldLadder", ladder_, 0);
    send(program_, "u_farRayBiasMeters", bias_, 0.0f);
    send(program_, "u_farLiveCellCount", count_, 0);
    send(program_, "u_farArrivalEligible", arrival_, 0);
    send(program_, "u_farClipNearRadius", near_, 0.0f);
    send(program_, "u_farClipFarRadius", far_, 0.0f);
}
void FarParameters::UseInstanceOrigin(bool enabled) noexcept {
    if (reachable(program_))
        send(program_, "u_useInstanceOrigin", instance_, enabled ? 1 : 0);
}
void FarParameters::Begin() noexcept {
    // One origin-mode transition at the boundary after live MDI, for either
    // selected far renderer. Ladder never inherits the live instance attribute.
    UseInstanceOrigin(false);
    first_ = true;
    tier_edge_ = 0;
}
bool FarParameters::Prepare(const FarWorldDrawCommand& command) noexcept {
    if (!reachable(program_) || !std::isfinite(command.view_ray_bias_meters) ||
        command.view_ray_bias_meters < 0 || command.live_cell_count < 0 ||
        command.live_cell_count > static_cast<std::int32_t>(kFarWorldLiveCellLimit))
        return false;
    if (first_) {
        send(program_, "u_farWorldLadder", ladder_, 1);
        send(
            program_, "u_farClipNearRadius", near_, static_cast<float>(kFarWorldInnerRadiusMeters));
        send(program_, "u_farClipFarRadius", far_, 0.0f);
        send(program_, "u_farLiveCellCount", count_, command.live_cell_count);
        first_ = false;
    }
    if (using_records_ != command.use_draw_record) {
        if (!SupportsRecords())
            return false;
        using_records_ = command.use_draw_record;
        send(program_, "u_farUseRecords", records_, using_records_ ? 1 : 0);
    }
    if (using_records_)
        return true;
    // Residency visits tier-contiguous V5 -> V1. Spacing, edge and radii are
    // tier invariants; every tile still uploads its exact origin/arrival spans.
    if (tier_edge_ != command.tile_edge_meters) {
        tier_edge_ = command.tile_edge_meters;
        send(program_, "u_farTileEdge", edge_, tier_edge_);
        send(program_,
             "u_farOuterRadius",
             outer_,
             static_cast<float>(command.horizontal_outer_clip_meters));
        send(program_, "u_farFinerOuterRadius", finer_outer_, FarWorldFinerOuterRadius(tier_edge_));
        send(program_,
             "u_farRayBiasMeters",
             bias_,
             static_cast<float>(command.view_ray_bias_meters));
    }
    send(program_, "u_farArrivalEligible", arrival_, command.arrival_eligible ? 1 : 0);
    std::array<glm::vec2, 4> spans{};
    static_assert(std::tuple_size_v<decltype(command.child_local_y_spans)> == 4);
    for (std::size_t i = 0; i < spans.size(); ++i)
        spans[i] = {command.child_local_y_spans[i][0], command.child_local_y_spans[i][1]};
    send(program_, "u_farChildY", children_, std::span<const glm::vec2>(spans));
    send(program_, "u_farOriginChunk", chunk_, glm::make_vec3(command.origin_chunk.data()));
    send(program_,
         "u_farOriginRemainder",
         remainder_,
         glm::make_vec3(command.origin_remainder.data()));
    send(
        program_, "u_farRelativeOrigin", relative_, glm::make_vec3(command.relative_origin.data()));
    send(program_, "u_farWorldOrigin", world_, glm::make_vec3(command.world_origin.data()));
    return true;
}
bool FarParameters::SupportsRecords() const noexcept {
    // Every other device keeps the records in a buffer of its own.
    return Gl::program_name(program_) ? records_ >= 0 : has_uniform_receiver();
}
} // namespace Rhi
} // namespace Luminumbra::Rendering
