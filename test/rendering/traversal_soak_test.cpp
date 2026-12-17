#include "luminumbra_client/app/TraversalSoak.h"
#include "luminumbra_client/rendering/passes/ChunkGeometryPool.h"
#include "luminumbra_common/world/FarWantedSet.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <glad/glad.h>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::World;
using namespace Luminumbra::Client::Measurement;

// No display or GL context. Only replace the driver calls used by the real
// allocator. Submitted slices are reusable on the next zero-wait poll.
void install_headless_driver() {
    glGenBuffers = glGenVertexArrays = [](GLsizei, GLuint* id) {
        *id = 1;
    };
    glDeleteBuffers = glDeleteVertexArrays = [](GLsizei, const GLuint*) {
    };
    glBindBuffer = [](GLenum, GLuint) {
    };
    glBindVertexArray = [](GLuint) {
    };
    glBufferStorage = [](GLenum, GLsizeiptr, const void*, GLbitfield) {
    };
    glMapBufferRange = [](GLenum target, GLintptr, GLsizeiptr size, GLbitfield) -> void* {
        static std::vector<VoxelVertex> vertices;
        static std::vector<u32> indices;
        if (target == GL_ARRAY_BUFFER) {
            vertices.resize(static_cast<std::size_t>(size) / sizeof(VoxelVertex));
            return vertices.data();
        }
        indices.resize(static_cast<std::size_t>(size) / sizeof(u32));
        return indices.data();
    };
    glBindVertexBuffer = [](GLuint, GLuint, GLintptr, GLsizei) {
    };
    glEnableVertexAttribArray = [](GLuint) {
    };
    glVertexAttribFormat = [](GLuint, GLint, GLenum, GLboolean, GLuint) {
    };
    glVertexAttribIFormat = [](GLuint, GLint, GLenum, GLuint) {
    };
    glVertexAttribBinding = glVertexBindingDivisor = [](GLuint, GLuint) {
    };
    glGetError = []() -> GLenum {
        return GL_NO_ERROR;
    };
    glFenceSync = [](GLenum, GLbitfield) {
        static int completion;
        return reinterpret_cast<GLsync>(&completion);
    };
    glClientWaitSync = [](GLsync, GLbitfield, GLuint64) -> GLenum {
        return GL_ALREADY_SIGNALED;
    };
    glDeleteSync = [](GLsync) {
    };
}

nlohmann::json smoke(const std::string& script) {
    std::istringstream input(script);
    const auto traversal = Traversal::read(input);
    install_headless_driver();
    Rendering::ChunkGeometryPool pool;
    std::vector<FarTileKey> wanted;
    std::vector<FarResidentTile> resident;
    nlohmann::json result = {{"schema", "luminumbra.traversal_soak_smoke.v1"}, {"script", script}};
    TraversalResourceRecords samples(static_cast<std::size_t>(traversal.expectedTicks));
    auto& frames = result["frame_samples"];
    auto& budget = result["far_budget"]["frames"];
    for (int tick = 1; tick <= traversal.expectedTicks; ++tick) {
        const auto start = std::chrono::steady_clock::now();
        const auto camera = traversal.sample(tick).position;
        if (ComputeFarWantedSet(camera[0], camera[2], wanted) != FarWantedError::None)
            throw std::runtime_error("invalid far camera");
        const auto plan = PlanFarEviction(camera[0], camera[2], resident, wanted, {});
        std::erase_if(resident, [&](const auto& tile) {
            return std::find(plan.evict.begin(), plan.evict.end(), tile.key) != plan.evict.end();
        });
        // Complete requested builds synchronously. Count actual resident records
        // separately from demand so a failure to retire a key remains observable.
        for (const auto& key :
             SelectFarBuilds(camera[0], camera[2], wanted, resident, wanted.size()))
            resident.push_back({key, {FarTileState::Uploaded, true, true}});
        const auto counters = AccumulateFarCounters(resident, wanted);

        // One live terrain upload and retirement per tick exercises the bounded
        // reclamation path even during stretches with no far tile churn.
        const VoxelVertex vertex{};
        const u32 index = 0;
        const auto handle = pool.allocate(&vertex, 1, &index, 1, nullptr);
        if (handle == Rendering::ChunkGeometryPool::kInvalid)
            throw std::runtime_error("geometry pool exhausted");
        pool.mark_submitted(pool.allocation(handle).block_index);
        pool.free(handle);
        const auto heap =
            wanted.capacity() * sizeof(FarTileKey) + resident.capacity() * sizeof(FarResidentTile);
        TraversalResources resources;
        {
            const TraversalResourceScope scope(resources);
            auto* sample = TraversalResourceScope::current();
            sample->gpu_bytes = pool.storage_bytes();
            sample->retired = pool.retired_count();
            sample->heap_bytes = heap;
        }
        if (TraversalResourceScope::current())
            throw std::runtime_error("traversal sample leaked across frames");
        const auto elapsed = std::chrono::steady_clock::now() - start;
        nlohmann::json sample = {
            {"frame", tick},
            {"frame_wall_ms", std::chrono::duration<double, std::milli>(elapsed).count()}};
        samples.append(resources);
        frames.push_back(std::move(sample));
        nlohmann::json row = {{"phase", "measured"},
                              {"timing_frame", tick},
                              {"elapsed_ms", tick * 1000.0 / traversal.tickRate}};
        for (std::size_t i = 0; i < counters.size(); ++i)
            row["tiers"].push_back({{"tier", i + 1},
                                    {"wanted", counters[i].wanted},
                                    {"covering", counters[i].uploaded}});
        budget.push_back(std::move(row));
    }
    pool.destroy();
    for (std::size_t i = 0; i < samples.size(); ++i)
        samples.at(i).publish(frames.at(i));
    return result;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2)
            throw std::runtime_error("expected a traversal file");
        std::ifstream input(argv[1], std::ios::binary);
        const std::string script{std::istreambuf_iterator<char>(input), {}};
        std::cout << smoke(script).dump() << '\n';
        return std::cout ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
