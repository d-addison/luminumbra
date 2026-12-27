#include "ClothPresentation.h"

#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/core/JobSystem.h"

#include <array>
#include <atomic>
#include <cmath>
#include <stdexcept>
#include <utility>

#include <glm/gtc/type_ptr.hpp>
#include <glm/matrix.hpp>

namespace Luminumbra::Rendering::Cloth {
namespace anim = luminumbra::animation;
namespace {
struct Sample {
    glm::vec3 position{};
    std::array<std::uint8_t, 4> joints{};
    glm::vec4 weights{};
};

struct Endpoint {
    std::size_t joint = 0;
    glm::vec4 bind{};
};

bool Resolve(std::span<const anim::Lms2Joint> joints,
             const std::string& name,
             glm::vec3 offset,
             Endpoint& out) {
    const auto hash = anim::HashJointName(name);
    bool found = false;
    for (std::size_t i = 0; i < joints.size(); ++i) {
        const auto& joint = joints[i];
        if (joint.nameHash != hash)
            continue;
        if (found || !anim::ValidInverseBind(joint.inverseBind))
            return false;
        // palette = global * inverseBind. Pre-apply bind once to the joint-local point.
        const auto bind = glm::inverse(glm::make_mat4(joint.inverseBind));
        out = {i, bind * glm::vec4(offset, 1)};
        for (int lane = 0; lane < 4; ++lane)
            if (!std::isfinite(out.bind[lane]))
                return false;
        found = true;
    }
    return found;
}
} // namespace

class Skin {
public:
    Asset::Ptr asset;
    std::size_t joints = 0;
    std::size_t morphs = 0;
    std::vector<Sample> samples;
    std::vector<glm::vec3> morph_positions;
    std::vector<std::array<Endpoint, 2>> endpoints;
};

SkinPtr BindSkin(Asset::Ptr asset, const anim::SkinnedMeshAsset& mesh, std::string& error) {
    error.clear();
    if (!asset || mesh.vertices.size() != asset->data().vertices || mesh.joints.empty() ||
        mesh.joints.size() > anim::kMaxJointsPerSkeleton ||
        mesh.morphTargets.size() > anim::kMaxSkinMorphs ||
        mesh.morphDeltas.size() != mesh.morphTargets.size() * mesh.vertices.size()) {
        error = "cloth mesh, palette or morph count mismatch";
        return {};
    }
    auto skin = std::make_shared<Skin>();
    skin->asset = std::move(asset);
    const auto& pattern = skin->asset->data();
    skin->joints = mesh.joints.size();
    skin->morphs = mesh.morphTargets.size();
    skin->samples.reserve(pattern.points.size());
    skin->morph_positions.reserve(pattern.points.size() * skin->morphs);
    for (const auto& point : pattern.points) {
        const auto& v = mesh.vertices[point.vertex];
        if (!anim::ValidSkinGeometry({&v, 1}, {}, static_cast<std::uint32_t>(skin->joints), 4)) {
            error = "invalid cloth source vertex";
            return {};
        }
        Sample sample;
        sample.position = glm::make_vec3(v.pos);
        for (int lane = 0; lane < 4; ++lane) {
            sample.joints[lane] = v.joints[lane];
            sample.weights[lane] = static_cast<float>(v.weights[lane]) / 255;
        }
        skin->samples.push_back(sample);
        for (std::size_t j = 0; j < skin->morphs; ++j) {
            const auto& delta = mesh.morphDeltas[j * mesh.vertices.size() + point.vertex];
            if (!anim::ValidMorphDelta(delta)) {
                error = "invalid cloth morph delta";
                return {};
            }
            skin->morph_positions.push_back(glm::make_vec3(delta.position.data()));
        }
    }
    for (const auto& c : pattern.capsules) {
        auto& ends = skin->endpoints.emplace_back();
        if (!Resolve(mesh.joints, c.joint_a, c.a, ends[0]) ||
            !Resolve(mesh.joints, c.joint_b, c.b, ends[1])) {
            error =
                "missing, ambiguous or invalid cloth joint for " + c.joint_a + " / " + c.joint_b;
            return {};
        }
    }
    return skin;
}

struct Presentation::Instance {
    explicit Instance(SkinPtr source)
        : skin(std::move(source))
        , solver(skin->asset)
        , targets(skin->samples.size())
        , body(skin->endpoints.size())
        , deltas(skin->asset->data().bindings.size()) {}

    SkinPtr skin;
    Solver solver;
    std::vector<glm::vec3> targets;
    std::vector<Segment> body;
    std::vector<glm::vec3> deltas;
    SkinFrame input;
    Result result = Result::Skinned;
    std::atomic<bool> done{true};

    Result solve() noexcept {
        if (input.palette.size() != 16 * skin->joints)
            return Result::Invalid;
        for (std::size_t j = 0; j < skin->morphs; ++j)
            if (!anim::ValidMorphWeight(input.morph[static_cast<int>(j)]))
                return Result::Invalid;

        const auto joint = [&](std::size_t slot) {
            return glm::make_mat4(input.palette.data() + 16 * slot);
        };
        for (std::size_t i = 0; i < targets.size(); ++i) {
            const auto& v = skin->samples[i];
            auto position = v.position;
            for (std::size_t j = 0; j < skin->morphs; ++j)
                position +=
                    input.morph[static_cast<int>(j)] * skin->morph_positions[i * skin->morphs + j];

            auto matrix = v.weights.x * joint(v.joints[0]);
            for (int lane = 1; lane < 4; ++lane)
                if (v.weights[lane] > 0)
                    matrix += v.weights[lane] * joint(v.joints[lane]);
            targets[i] = glm::vec3(input.model * (matrix * glm::vec4(position, 1)));
        }
        const auto world = [&](const Endpoint& end) {
            return glm::vec3(input.model * (joint(end.joint) * end.bind));
        };
        for (std::size_t i = 0; i < body.size(); ++i) {
            const auto& ends = skin->endpoints[i];
            body[i] = {world(ends[0]), world(ends[1])};
        }
        const auto state = solver.step(input.frame, targets, body);
        if (state == Result::Simulated && !solver.displacements(deltas))
            return Result::Invalid;
        return state;
    }

    static void Run(void* payload) noexcept {
        auto& task = *static_cast<Instance*>(payload);
        task.result = task.solve();
        task.done.store(true, std::memory_order_release);
        task.done.notify_one();
    }
};

std::size_t Presentation::add(SkinPtr skin) {
    if (!skin)
        throw std::invalid_argument("cloth presentation requires a bound skin");
    auto instance = std::make_shared<Instance>(std::move(skin));
    m_active.reserve(m_instances.size() + 1);
    m_instances.push_back(std::move(instance));
    return m_instances.size() - 1;
}

bool Presentation::remove(std::size_t slot, std::size_t* moved_from) noexcept {
    if (slot >= m_instances.size())
        return false;
    const std::size_t last = m_instances.size() - 1;
    if (slot != last)
        m_instances[slot] = std::move(m_instances[last]);
    m_instances.pop_back();
    if (moved_from)
        *moved_from = last;
    return true;
}

bool Presentation::advance(Settings settings, std::span<const SkinFrame> frames, JobSystem* jobs) {
    m_submitted = 0;
    if (!settings.enabled || frames.size() != m_instances.size()) {
        for (const auto& task : m_instances)
            task->result = settings.enabled ? Result::Invalid : Result::Skinned;
        return !settings.enabled;
    }
    m_active.clear();
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& task = m_instances[i];
        auto frame = frames[i].frame;
        frame.teleport |= task->result == Result::Skinned || task->result == Result::Invalid ||
                          task->result == Result::Frozen;
        if (!frame.visible || !task->skin->asset->level(frame.distance)) {
            task->result = task->solver.step(frame, {}, {});
            continue;
        }
        task->input = frames[i];
        task->input.frame = frame;
        m_active.push_back(i);
    }
    const bool parallel = jobs && m_active.size() > 1 && !JobSystem::is_worker_thread();
    for (std::size_t k = 0; k < m_active.size(); ++k) {
        const auto& task = m_instances[m_active[k]];
        // Keep at least the final active garment on the caller, and dispatch only when
        // an idle worker can pick up the task immediately without queueing behind
        // unrelated jobs. Never wait on a worker or allocate a batch completion handle.
        if (parallel && k + 1 < m_active.size()) {
            task->done.store(false, std::memory_order_relaxed);
            if (jobs->try_dispatch_available(Instance::Run, task, JobPriority::High)) {
                ++m_submitted;
                continue;
            }
            task->done.store(true, std::memory_order_relaxed);
        }
        task->result = task->solve();
    }
    bool valid = true;
    for (const auto& task : m_instances) {
        if (!task->done.load(std::memory_order_acquire))
            task->done.wait(false, std::memory_order_acquire);
        task->input.palette = {};
        valid &= task->result != Result::Invalid;
    }
    return valid;
}

Deformation Presentation::output(std::size_t slot) const noexcept {
    if (slot >= m_instances.size())
        return {Result::Invalid, {}, {}, 0, false};
    const auto& task = *m_instances[slot];
    if (task.result != Result::Simulated)
        return {task.result, {}, {}, 0, false};
    const auto& asset = task.skin->asset->data();
    return {task.result, asset.bindings, task.deltas, asset.vertices, task.solver.refitted()};
}

bool Deformation::apply(std::span<glm::vec3> positions) const noexcept {
    if (result != Result::Simulated || positions.size() != vertices ||
        bindings.size() != deltas.size())
        return false;
    for (const auto& binding : bindings)
        if (binding.vertex >= positions.size())
            return false;
    for (std::size_t i = 0; i < bindings.size(); ++i)
        positions[bindings[i].vertex] += deltas[i];
    return true;
}
} // namespace Luminumbra::Rendering::Cloth
