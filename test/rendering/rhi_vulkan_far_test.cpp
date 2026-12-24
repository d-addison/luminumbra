#include "rhi_vulkan_terrain.h"

#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/FarWorldRenderer.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/rhi/FarDraw.h"
#include "luminumbra_client/rendering/rhi/diligent/FarDraw.h"
#include "pass_resource_probe.h"

#include <chrono>
#include <cmath>
#include <optional>
#include <thread>

namespace VulkanTest {
namespace {
using namespace Luminumbra;
using Slot = FarVolumePoolSlot;
using Rhi::DiligentBackend::FarVolumeVkDriver;

// Waves of land with a lake between them.
class Hills final : public FarWorldPristineFixture {
public:
    std::uint64_t content_identity() const noexcept override {
        return 93;
    }
    std::uint64_t owned_bytes() const noexcept override {
        return sizeof(*this);
    }
    std::optional<float> Height(std::int64_t x, std::int64_t z) const override {
        return 18 + 14 * std::sin(float(x) / 45) * std::cos(float(z) / 60);
    }
    std::optional<World::FarVolumeSample> Sample(const World::FarVolumePosition& at,
                                                 float height,
                                                 std::uint32_t,
                                                 World::FarCaveMode) const override {
        return World::FarVolumeSample{static_cast<float>(at.y) - height, 3};
    }
    FarWorldWaterCapability WaterCapability() const noexcept override {
        return FarWorldWaterCapability::Wet;
    }
    std::optional<FarWorldWaterBound> WaterBound(const World::FarTileKey&) const override {
        return FarWorldWaterBound{false, 16, 16};
    }
    std::optional<FarWorldWaterSample> WaterSample(std::int64_t, std::int64_t) const override {
        return FarWorldWaterSample{true, 16};
    }
};

// Gives every call to OpenGL and then to Vulkan. The names and places that the two hand
// out may differ, so the ones of OpenGL stand for both.
class BothDrivers final : public FarVolumeGpuDriver {
public:
    BothDrivers(std::unique_ptr<FarVolumeGpuDriver> gl, std::unique_ptr<FarVolumeGpuDriver> vulkan)
        : gl_(std::move(gl))
        , vulkan_(std::move(vulkan))
        , opengl_(Rhi::current_device()) {}

    bool pooled = true; // False sends every tile to buffers of its own.
    std::size_t tiles = 0, lists = 0, records = 0, own_buffers = 0;

    bool ValidContext() const noexcept override {
        return gl_->ValidContext() && vulkan_->ValidContext();
    }
    bool HasError() noexcept override {
        return same([](auto& driver) { return driver.HasError(); });
    }
    bool AcquirePooledTile(const void* vertices,
                           std::uint64_t vertex_bytes,
                           const void* indices,
                           std::uint64_t index_bytes,
                           Slot& slot) noexcept override {
        Slot other;
        if (!pooled || !gl_->AcquirePooledTile(vertices, vertex_bytes, indices, index_bytes, slot))
            return false;
        EXPECT_TRUE(
            vulkan_->AcquirePooledTile(vertices, vertex_bytes, indices, index_bytes, other));
        slots_[slot.vertex_offset] = other;
        return true;
    }
    void ReleasePooledTile(const Slot& slot) noexcept override {
        vulkan_->ReleasePooledTile(slots_.at(slot.vertex_offset));
        slots_.erase(slot.vertex_offset);
        gl_->ReleasePooledTile(slot);
    }
    bool DrawOwnedPooledTile(const Slot& slot, std::int32_t count) noexcept override {
        ++tiles;
        return same(slot, [&](auto& driver, const Slot& own) {
            return driver.DrawOwnedPooledTile(own, count);
        });
    }
    bool DrawPooledTile(const Slot& slot, std::int32_t count) noexcept override {
        return same(
            slot, [&](auto& driver, const Slot& own) { return driver.DrawPooledTile(own, count); });
    }
    bool FarDrawRecordsAvailable() const noexcept override {
        return gl_->FarDrawRecordsAvailable() && vulkan_->FarDrawRecordsAvailable();
    }
    bool BeginFarDrawRecords() noexcept override {
        return same([](auto& driver) { return driver.BeginFarDrawRecords(); });
    }
    bool AppendFarDrawRecord(const Slot& slot,
                             const FarDrawRecordValues& values,
                             std::int32_t count,
                             std::uint32_t& index) noexcept override {
        ++records;
        return same(slot, [&](auto& driver, const Slot& own) {
            return driver.AppendFarDrawRecord(own, values, count, index);
        });
    }
    bool DrawOwnedFarDrawRecords() noexcept override {
        ++lists;
        bool expected = false;
        {
            // It culls with images that only OpenGL has.
            const Rhi::DeviceScope scope(opengl_);
            expected = gl_->DrawOwnedFarDrawRecords();
        }
        EXPECT_EQ(vulkan_->DrawOwnedFarDrawRecords(), expected);
        return expected;
    }
    bool UploadFarDrawRecords() noexcept override {
        return same([](auto& driver) { return driver.UploadFarDrawRecords(); });
    }
    bool BindFarDrawRecordPass() noexcept override {
        return same([](auto& driver) { return driver.BindFarDrawRecordPass(); });
    }
    bool DrawOwnedPooledTileRecord(const Slot& slot,
                                   std::int32_t count,
                                   std::uint32_t index) noexcept override {
        return same(slot, [&](auto& driver, const Slot& own) {
            return driver.DrawOwnedPooledTileRecord(own, count, index);
        });
    }
    void GetVertexArrayBinding(std::uint32_t& name) noexcept override {
        gl_->GetVertexArrayBinding(name);
    }
    void GetVertexBufferBinding(std::uint32_t& name) noexcept override {
        gl_->GetVertexBufferBinding(name);
    }
    void CreateVertexArray(std::uint32_t& name) noexcept override {
        gl_->CreateVertexArray(name);
        vulkan_->CreateVertexArray(arrays_[name]);
    }
    void CreateBuffer(std::uint32_t& name) noexcept override {
        gl_->CreateBuffer(name);
        vulkan_->CreateBuffer(buffers_[name]);
    }
    void DeleteVertexArray(std::uint32_t name) noexcept override {
        gl_->DeleteVertexArray(name);
        vulkan_->DeleteVertexArray(known(arrays_, name));
    }
    void DeleteBuffer(std::uint32_t name) noexcept override {
        gl_->DeleteBuffer(name);
        vulkan_->DeleteBuffer(known(buffers_, name));
    }
    // The caller puts back what OpenGL had bound before, which Vulkan need not know.
    void BindVertexArray(std::uint32_t name) noexcept override {
        gl_->BindVertexArray(name);
        vulkan_->BindVertexArray(known(arrays_, name));
    }
    void BindBuffer(FarVolumeBufferKind kind, std::uint32_t name) noexcept override {
        gl_->BindBuffer(kind, name);
        vulkan_->BindBuffer(kind, known(buffers_, name));
    }
    void UploadBuffer(FarVolumeBufferKind kind,
                      std::intptr_t bytes,
                      const void* data) noexcept override {
        gl_->UploadBuffer(kind, bytes, data);
        vulkan_->UploadBuffer(kind, bytes, data);
    }
    void GetBufferBytes(FarVolumeBufferKind kind, std::int64_t& bytes) noexcept override {
        std::int64_t other = 0;
        gl_->GetBufferBytes(kind, bytes);
        vulkan_->GetBufferBytes(kind, other);
        EXPECT_EQ(other, bytes);
    }
    void SetAttribute(FarVolumeVertexAttribute attribute,
                      std::int32_t stride,
                      std::size_t offset) noexcept override {
        gl_->SetAttribute(attribute, stride, offset);
        vulkan_->SetAttribute(attribute, stride, offset);
    }
    void EnableAttribute(FarVolumeVertexAttribute attribute) noexcept override {
        gl_->EnableAttribute(attribute);
        vulkan_->EnableAttribute(attribute);
    }
    bool BindLiveOwnership(std::span<const FarWorldLiveCell> cells) noexcept override {
        return same([&](auto& driver) { return driver.BindLiveOwnership(cells); });
    }
    void UnbindLiveOwnership() noexcept override {
        gl_->UnbindLiveOwnership();
        vulkan_->UnbindLiveOwnership();
    }
    std::uint32_t TakeDrainedErrorCount() noexcept override {
        const auto expected = gl_->TakeDrainedErrorCount();
        EXPECT_EQ(vulkan_->TakeDrainedErrorCount(), expected);
        return expected;
    }
    void ReleaseLiveOwnership() noexcept override {
        gl_->ReleaseLiveOwnership();
        vulkan_->ReleaseLiveOwnership();
    }
    bool SubmissionStateOwned() const noexcept override {
        return gl_->SubmissionStateOwned();
    }
    bool DrawOwnedTile(std::uint32_t array,
                       std::uint32_t vertices,
                       std::uint32_t indices,
                       std::int32_t count) noexcept override {
        ++own_buffers;
        const bool drawn = gl_->DrawOwnedTile(array, vertices, indices, count);
        EXPECT_EQ(
            vulkan_->DrawOwnedTile(
                known(arrays_, array), known(buffers_, vertices), known(buffers_, indices), count),
            drawn);
        return drawn;
    }
    bool DrawIndexed(std::int32_t count) noexcept override {
        return same([&](auto& driver) { return driver.DrawIndexed(count); });
    }

private:
    using Names = std::map<std::uint32_t, std::uint32_t>;
    static std::uint32_t known(const Names& names, std::uint32_t name) {
        const auto found = names.find(name);
        return found == names.end() ? 0 : found->second;
    }
    template<class Call>
    bool same(const Call& call) {
        const bool expected = call(*gl_);
        EXPECT_EQ(call(*vulkan_), expected);
        return expected;
    }
    template<class Call>
    bool same(const Slot& slot, const Call& call) {
        const bool expected = call(*gl_, slot);
        EXPECT_EQ(call(*vulkan_, slots_.at(slot.vertex_offset)), expected);
        return expected;
    }
    std::unique_ptr<FarVolumeGpuDriver> gl_, vulkan_;
    Rhi::Device& opengl_;
    std::map<std::uint64_t, Slot> slots_;
    Names arrays_, buffers_;
};

class RhiVulkanFar : public VulkanLockstep {
protected:
    static constexpr unsigned wide = 64, high = 32;
    using Texel = std::array<std::uint8_t, 4>;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        image_tolerance = 4e-3f;
        relative_tolerance = 1e-3f; // One step at half precision.
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glViewport(0, 0, wide, high);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        camera.Zoom = 60;
        camera.Position = {eye[0], eye[1], eye[2]};
        camera.Front = glm::normalize(glm::vec3(-248, -60, -248));
        context.camera = &camera;
        context.registry = &registry;
        context.frustum_planes = planes.data();
        context.isolation = &isolation;
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
        input.root_path = LUMINUMBRA_SOURCE_ROOT;
        input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
            return TerrainSubmitStats{};
        };
        pass.init_geometry_shader(input.root_path);
        pass.init_instanced_static_mesh(input.root_path);
        pass.init_skinned_mesh(input.root_path);
        pass.init_gbuffer(registry, wide, high);
        ASSERT_TRUE(pass.gbuffer().target);
        const std::vector<Texel> rows(4, Texel{64, 128, 192, 0});
        const std::vector<Texel> layers{{61, 177, 99, 255}, {128, 128, 255, 255}};
        context.material_lut =
            RenderProbe::Texture(context, "material_lut", image(GL_TEXTURE_2D, rows));
        context.terrain_textures = context.terrain_normals =
            RenderProbe::Array(registry, "terrain", image(GL_TEXTURE_2D_ARRAY, layers));
        input.far_selection =
            SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None);
        ASSERT_EQ(input.far_selection.effective, FarWorldMode::Ladder);
        camera.SelectFarWorldPlane(FarWorldMode::Ladder);
        const auto projection = camera.GetProjectionMatrix(float(wide), float(high));
        context.prev_view_proj = projection * camera.GetViewMatrix();
        context.set_gbuffer_depth_contract(true, projection, context.taau_jitter_ndc);
        jobs.startup(2);
    }
    void TearDown() override {
        land.reset();
        culling.clear(); // It belongs to the device.
        jobs.shutdown();
        glUseProgram(0);
        pass.reset_shaders();
        pass.destroy_skinned_mesh();
        pass.destroy_instanced_static_mesh();
        pass.destroy_gbuffer(registry);
        VulkanLockstep::TearDown();
    }

    GLuint image(GLenum target, const std::vector<Texel>& texels) {
        const auto rows = static_cast<GLsizei>(texels.size());
        GLuint name = 0;
        glCreateTextures(target, 1, &name);
        names.push_back(name);
        if (target == GL_TEXTURE_2D) {
            glTextureStorage2D(name, 1, GL_RGBA8, 1, rows);
            glTextureSubImage2D(name, 0, 0, 0, 1, rows, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
        } else {
            glTextureStorage3D(name, 1, GL_RGBA8, 1, 1, rows);
            glTextureSubImage3D(
                name, 0, 0, 0, 0, 1, 1, rows, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
        }
        glTextureParameteri(name, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(name, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        return name;
    }

    // Builds the tiles through the real queue and sends them to both devices.
    void settle(bool pooled) {
        auto reference = Rhi::make_far_volume_driver();
        std::unique_ptr<FarVolumeGpuDriver> other;
        { // As the client asks for one.
            const Rhi::DeviceScope scope(*draws);
            other = Rhi::make_far_volume_driver();
        }
        ASSERT_TRUE(dynamic_cast<FarVolumeVkDriver*>(other.get()));
        auto both = std::make_unique<BothDrivers>(std::move(reference), std::move(other));
        drivers = both.get();
        drivers->pooled = pooled;
        land = std::make_unique<FarWorldRenderer>(FarWorldMode::Ladder);
        land->InstallBackend(std::move(both));
        ASSERT_EQ(land->BindFixture(
                      jobs, std::make_shared<const Hills>(), 1, 1, FarWorldDevelopmentLimits()),
                  FarWorldRefusal::None);
        for (const World::FarTileKey key : {World::FarTileKey{2, -1, -1}, {2, -2, -1}, {2, -1, -2}})
            wanted.push_back({{1, 93, 0, key, 1, 1},
                              {{static_cast<std::size_t>(key.tier), key.tx, key.tz},
                               World::FarVolumeCoverageSpan{-32, 256}},
                              0});
        const auto settled = [&](const auto& request) {
            const auto seen = land->Residency()->Observe(request.identity.key);
            return seen && seen->eligibility == FarVolumeEligibility::Settled;
        };
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        do {
            ASSERT_TRUE(land->AdvanceFrame(++context.frame_index, eye, wanted));
            std::this_thread::yield();
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        } while (!std::ranges::all_of(wanted, settled));
    }

    // One frame. Owned cells leave a hole for near land.
    FarWorldSubmitStats frame(bool with_records, bool owned_cells = false) {
        FarWorldSubmitStats drawn;
        input.submit_ladder = [&](const FarWorldPrepareDraw& given) {
            auto prepare = given;
            prepare.allow_records = given.allow_records && with_records;
            land->BeginLiveOwnership(context.frame_index);
            // Chunks around the point that the camera looks at.
            for (int cell = 0; owned_cells && cell < 9 * 9 * 10; ++cell) {
                FarWorldLiveUpload upload;
                upload.cell = {cell % 9 - 20, cell / 81 - 3, cell / 9 % 9 - 20, 0};
                upload.snapshot_version = upload.uploaded_version = 7;
                upload.uploaded_indices = 3;
                upload.valid_allocation = true;
                EXPECT_TRUE(land->AddLiveUpload(upload));
            }
            EXPECT_TRUE(land->FinishLiveOwnership());
            std::optional<Rhi::TerrainStream::FarScope> opengl, other;
            if (near_land) {
                opengl.emplace(*near_land);
                other.emplace(culling.vulkan);
            }
            return drawn = submit_far_land([&] { return land->Submit(eye, prepare); });
        };
        lockstep([&] {
            const auto stats = pass.execute(context, entities, input, {.cull_enabled = GL_TRUE});
            EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        });
        EXPECT_EQ(drawn.refused, 0u);
        EXPECT_GT(drawn.draws, 0u);
        EXPECT_GT(drawn.water_indices, 0u);
        EXPECT_GT(drawn.indices, drawn.water_indices) << "land as well as water";
        const auto depth = gl_values(registry.texture("gbuffer_depth"));
        EXPECT_GT(std::ranges::count_if(depth, [](float z) { return z > 0; }), wide * high / 8);
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return drawn;
    }

    const std::array<double, 3> eye{0, 80, 0};
    Camera camera;
    JobSystem jobs;
    entt::registry entities;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    std::array<glm::vec4, 6> planes{};
    RenderContext context;
    GBufferPassInput input;
    GBufferPass pass;
    std::unique_ptr<FarWorldRenderer> land;
    std::vector<FarVolumeWantedRequest> wanted;
    BothDrivers* drivers = nullptr;
    // Set when the depth of near land may hide tiles.
    Rhi::TerrainStream* near_land = nullptr;
    CullingStreams culling;
};

TEST_F(RhiVulkanFar, MatchesALadderDrawnFromOneList) {
    ASSERT_NO_FATAL_FAILURE(settle(true));
    frame(true);
    EXPECT_EQ(drivers->lists, 1u);
    EXPECT_GT(drivers->records, 1u);
    EXPECT_EQ(drivers->tiles, 0u);
    const auto whole = gl_values(registry.texture("gbuffer_depth"));
    frame(true); // The records are still on the devices.
    EXPECT_EQ(gl_values(registry.texture("gbuffer_depth")), whole);
    frame(true, true);
    EXPECT_EQ(drivers->lists, 3u);
    EXPECT_NE(gl_values(registry.texture("gbuffer_depth")), whole) << "near land owns some cells";
}

TEST_F(RhiVulkanFar, LeavesOutTilesBehindNearLand) {
    ASSERT_NO_FATAL_FAILURE(settle(true));
    TerrainChunks ground;
    const auto right = glm::normalize(glm::cross(camera.Front, glm::vec3(0, 1, 0)));
    ASSERT_NO_FATAL_FAILURE(ground.add_wall(camera.Position + camera.Front * 20.f,
                                            right * 60.f,
                                            glm::cross(right, camera.Front) * 40.f));
    ASSERT_NO_FATAL_FAILURE(culling.prepare(*draws, ground.stream));
    near_land = &ground.stream;
    input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
        submit_terrain(ground.pool, ground.stream, ground.submission(), &culling.vulkan);
        return TerrainSubmitStats{};
    };
    const auto next = [&] {
        EXPECT_TRUE(land->AdvanceFrame(++context.frame_index, eye, wanted));
        culling.begin({.resources = &registry,
                       .depth = registry.texture("gbuffer_depth"),
                       .width = wide,
                       .height = high,
                       .frame = context.frame_index,
                       .eye = camera.Position,
                       .forward = camera.Front,
                       .projection = context.gbuffer_projection,
                       .view = camera.GetViewMatrix()});
        drivers->records = 0;
        frame(true);
        EXPECT_GT(drivers->records, 1u);
        return culling.left(*vulkan);
    };
    EXPECT_LT(next(), drivers->records);
    const auto walled = gl_values(registry.texture("gbuffer_depth"));
    ground.origins[0].y += 1000; // Now they are in view.
    EXPECT_EQ(next(), drivers->records);
    EXPECT_NE(gl_values(registry.texture("gbuffer_depth")), walled);
    near_land = nullptr;
}

TEST_F(RhiVulkanFar, MatchesALadderDrawnTileByTile) {
    ASSERT_NO_FATAL_FAILURE(settle(true));
    const auto drawn = frame(false);
    EXPECT_GT(drawn.draws, 1u);
    EXPECT_EQ(drivers->lists, 0u);
    EXPECT_GE(drivers->tiles, drawn.draws);
    frame(false, true);
}

TEST_F(RhiVulkanFar, MatchesTilesInBuffersOfTheirOwn) {
    ASSERT_NO_FATAL_FAILURE(settle(false));
    const auto drawn = frame(true);
    EXPECT_GE(drivers->own_buffers, drawn.draws);
    EXPECT_EQ(drivers->lists, 0u);
}

TEST_F(RhiVulkanFar, ReportsADrawOutsideAPassOnce) {
    FarVolumeVkDriver driver(*vulkan, *draws);
    std::array<FarTileVertex, 3> triangle{};
    const std::array<std::uint32_t, 3> indices{0, 1, 2};
    Slot slot;
    EXPECT_FALSE(driver.FarDrawRecordsAvailable()) << "no storage before the first tile";
    ASSERT_TRUE(driver.AcquirePooledTile(
        triangle.data(), sizeof(triangle), indices.data(), sizeof(indices), slot));
    EXPECT_TRUE(driver.FarDrawRecordsAvailable());
    EXPECT_FALSE(driver.DrawOwnedPooledTile(slot, 3)) << "nobody owns the live cells";
    EXPECT_FALSE(driver.HasError());
    ASSERT_TRUE(driver.BindLiveOwnership({}));
    EXPECT_FALSE(driver.BindLiveOwnership({}));
    EXPECT_FALSE(driver.DrawOwnedPooledTile(slot, 3));
    EXPECT_EQ(draws->last_refusal(), "no pass is drawing terrain");
    driver.UnbindLiveOwnership();
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 1u);
    EXPECT_EQ(driver.TakeDrainedErrorCount(), 0u);
    EXPECT_FALSE(driver.HasError());
    EXPECT_FALSE(driver.UploadFarDrawRecords()) << "nothing was begun";
    driver.ReleasePooledTile(slot);
}

// The distant land from before the ladder: whole regions, drawn by the pass that the client uses.
TEST_F(RhiVulkanFar, MatchesRegions) {
    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;
    constexpr u32 side = 24;
    for (u32 z = 0; z <= side; ++z)
        for (u32 x = 0; x <= side; ++x) {
            const float height = 11 * std::sin(float(x) / 3) * std::cos(float(z) / 4);
            const glm::vec3 slope(-0.4f * std::cos(float(x) / 3), 1, 0.3f * std::sin(float(z) / 4));
            vertices.push_back({{x * 11.0f, height, z * 11.0f}, glm::normalize(slope), 3});
        }
    for (u32 z = 0; z < side; ++z)
        for (u32 x = 0; x < side; ++x) {
            const u32 corner = z * (side + 1) + x, below = corner + side + 1;
            for (const u32 index : {corner, below, corner + 1, corner + 1, below, below + 1})
                indices.push_back(index);
        }
    const auto on_gl = Rhi::upload_far_region(vertices, indices, "test region");
    EXPECT_EQ(Rhi::region_mesh(on_gl), nullptr);
    Rhi::FarRegionMesh on_vulkan;
    {
        const Rhi::DeviceScope scope(*draws);
        on_vulkan = Rhi::upload_far_region(vertices, indices, "test region");
    }
    ASSERT_NE(Rhi::region_mesh(on_vulkan), nullptr);
    const auto count = static_cast<u32>(indices.size());

    std::vector<float> depths[2];
    input.far_selection =
        SelectFarWorld(FarWorldMode::Legacy, FarWorldPurpose::World, FarWorldRefusal::None);
    for (const float clip : {0.0f, 170.0f}) { // Then without the land near the camera.
        SCOPED_TRACE(clip);
        input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
            return submit_far_land([&] {
                const auto program = terrain_program();
                auto identity = [](Rhi::ProgramHandle) {
                };
                const Rhi::FarRegionDraw command{HistoryClass::Rigid,
                                                 Rhi::ParameterWriter(identity)};
                const Rhi::FarRegionPass regions(program, clip);
                for (const glm::vec3 place :
                     {glm::vec3(-300, 0, -300), glm::vec3(-264, 14, -340)}) {
                    const auto model = glm::translate(glm::mat4(1), place);
                    Rhi::set_uniform(program, "u_useInstanceOrigin", 0);
                    Rhi::set_uniform(program, "model", model);
                    Rhi::set_uniform(
                        program,
                        "normalMatrix",
                        glm::transpose(glm::inverse(glm::mat3(camera.GetViewMatrix() * model))));
                    regions.draw(on_gl, count, command);
                    const Rhi::DeviceScope scope(*draws);
                    regions.draw(on_vulkan, count, command);
                }
                return TerrainSubmitStats{};
            });
        };
        lockstep([&] { (void)pass.execute(context, entities, input, {.cull_enabled = GL_TRUE}); });
        depths[clip > 0] = gl_values(registry.texture("gbuffer_depth"));
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    }
    const auto drawn = [](const auto& depth) {
        return std::ranges::count_if(depth, [](float z) { return z > 0; });
    };
    EXPECT_GT(drawn(depths[0]), wide * high / 8);
    EXPECT_GT(drawn(depths[1]), 0);
    EXPECT_LT(drawn(depths[1]), drawn(depths[0])) << "the near land was not cut away";
}
} // namespace
} // namespace VulkanTest
