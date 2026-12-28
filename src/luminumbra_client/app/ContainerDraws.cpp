#include "app/ContainerDraws.h"

#include "app/StandInShapes.h"

#include <algorithm>
#include <array>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <map>
#include <numbers>
#include <string>
#include <utility>

namespace Luminumbra::Client::App {
namespace {

using Rendering::StaticDrawSnapshot;
using Rendering::StaticGrain;
using Rendering::StaticMesh;

constexpr int kLidSteps = 9;
constexpr double kLidDegrees = 105.0;
constexpr float kWall = 0.03f;
constexpr float kLidShare = 0.28f; // of the height

struct Chest {
    std::shared_ptr<const StaticMesh> body, body_iron;
    std::shared_ptr<const StaticMesh> lid, lid_iron; // about its hinge
    glm::dvec3 hinge{};
};

// Of this outside size, standing on the origin with its front to +Z.
Chest BuildChest(const std::array<std::int32_t, 3>& half_mm) {
    const glm::vec3 half = glm::vec3(half_mm[0], half_mm[1], half_mm[2]) / 1000.0f;
    const float lid = 2.0f * half.y * kLidShare;
    const float rim = 2.0f * half.y - lid;
    const std::string size = std::to_string(half_mm[0]) + "x" + std::to_string(half_mm[1]) + "x" +
                             std::to_string(half_mm[2]);
    const std::array<StandInBox, 5> walls{
        {{{0.0f, 0.5f * kWall, 0.0f}, {half.x - kWall, 0.5f * kWall, half.z - kWall}},
         {{0.0f, 0.5f * rim, half.z - 0.5f * kWall}, {half.x, 0.5f * rim, 0.5f * kWall}},
         {{0.0f, 0.5f * rim, 0.5f * kWall - half.z}, {half.x, 0.5f * rim, 0.5f * kWall}},
         {{half.x - 0.5f * kWall, 0.5f * rim, 0.0f}, {0.5f * kWall, 0.5f * rim, half.z - kWall}},
         {{0.5f * kWall - half.x, 0.5f * rim, 0.0f}, {0.5f * kWall, 0.5f * rim, half.z - kWall}}}};
    const float band = 0.62f * half.x;
    const std::array<StandInBox, 3> body_iron{
        {{{band, 0.5f * rim, 0.0f}, {0.025f, 0.5f * rim - 0.004f, half.z + 0.006f}},
         {{-band, 0.5f * rim, 0.0f}, {0.025f, 0.5f * rim - 0.004f, half.z + 0.006f}},
         {{0.0f, rim - 0.05f, half.z}, {0.05f, 0.045f, 0.012f}}}};
    // From the hinge at the back edge, the lid reaches forward along +Z.
    const std::array<StandInBox, 1> top{
        {{{0.0f, 0.5f * lid, half.z}, {half.x, 0.5f * lid, half.z}}}};
    const std::array<StandInBox, 3> lid_iron{
        {{{band, 0.5f * lid, half.z}, {0.025f, 0.5f * lid + 0.006f, half.z + 0.006f}},
         {{-band, 0.5f * lid, half.z}, {0.025f, 0.5f * lid + 0.006f, half.z + 0.006f}},
         {{0.0f, 0.03f, 2.0f * half.z}, {0.035f, 0.04f, 0.016f}}}};
    return {.body = StandInMesh("container/standin/body/" + size, walls),
            .body_iron = StandInMesh("container/standin/bands/" + size, body_iron),
            .lid = StandInMesh("container/standin/lid/" + size, top),
            .lid_iron = StandInMesh("container/standin/lid_bands/" + size, lid_iron),
            .hinge = {0.0, rim, -half.z}};
}

int LidStep(const Containers::ContainerComponent& state) {
    const int left = std::min<int>(state.settle_remaining, kLidSteps);
    switch (state.lid) {
        case Containers::LidState::Closed:
            return 0;
        case Containers::LidState::Opening:
            return kLidSteps - left;
        case Containers::LidState::Open:
            return kLidSteps;
        case Containers::LidState::Closing:
            return left;
    }
    return 0;
}

std::shared_ptr<const StaticDrawSnapshot> Shapes(const Chest& chest, int step) {
    static const auto wood =
        StandInMaterial("container/standin/wood", {0.27, 0.17, 0.095}, 0.82, StaticGrain::Wood);
    static const auto iron = StandInMaterial(
        "container/standin/iron", {0.12, 0.115, 0.11}, 0.55, StaticGrain::None, 0.6);
    auto out = std::make_shared<StaticDrawSnapshot>();
    out->draws.push_back(StandInDraw("body", chest.body, wood));
    out->draws.push_back(StandInDraw("bands", chest.body_iron, iron));
    const double turn =
        -kLidDegrees * std::numbers::pi / 180.0 * static_cast<double>(step) / kLidSteps;
    const auto place =
        glm::rotate(glm::translate(glm::dmat4(1.0), chest.hinge), turn, glm::dvec3(1.0, 0.0, 0.0));
    for (auto draw :
         {StandInDraw("lid", chest.lid, wood), StandInDraw("lid_bands", chest.lid_iron, iron)}) {
        std::copy_n(glm::value_ptr(place), draw.model.size(), draw.model.begin());
        out->draws.push_back(std::move(draw));
    }
    return out;
}

const Chest& ChestOf(const std::array<std::int32_t, 3>& half_mm) {
    static std::map<std::array<std::int32_t, 3>, Chest> chests;
    const auto found = chests.find(half_mm);
    return found != chests.end() ? found->second
                                 : chests.emplace(half_mm, BuildChest(half_mm)).first->second;
}

} // namespace

ContainerSnapshot ContainerDraws::Frame(const world::WorldContainers* containers,
                                        const glm::vec3& eye) {
    struct Shown {
        const world::PlacedContainer* placed;
        const luminumbra::game::ContainerBody* body;
        int step;
    };
    std::vector<Shown> shown;
    std::vector<std::int64_t> key;
    if (containers) {
        for (const auto& placed : containers->All()) {
            const auto* body = containers->BodyOf(placed);
            const auto* state = containers->StateOf(placed);
            if (!body || !state || glm::distance(placed.Position(), eye) > kReachMetres)
                continue;
            const int step = LidStep(*state);
            shown.push_back({&placed, body, step});
            key.insert(key.end(), {placed.id, placed.quarter_turns, step});
            key.insert(key.end(), placed.position_mm.begin(), placed.position_mm.end());
        }
    }
    if (shown.empty()) {
        m_key.clear();
        m_shown.reset();
        m_world.reset();
        m_combined.reset();
        return nullptr;
    }
    if (m_shown && key == m_key)
        return m_shown;
    auto next = std::make_shared<StaticDrawSnapshot>();
    next->revision = ++m_revision;
    for (const auto& [placed, body, step] : shown) {
        const auto place =
            glm::rotate(glm::translate(glm::dmat4(1.0), glm::dvec3(placed->Position())),
                        0.5 * std::numbers::pi * placed->quarter_turns,
                        glm::dvec3(0.0, 1.0, 0.0));
        Rendering::StaticMatrix4 matrix{};
        std::copy_n(glm::value_ptr(place), matrix.size(), matrix.begin());
        const auto draws = Rendering::PlaceStaticDraws(*Shapes(ChestOf(body->half_mm), step),
                                                       "container_" + std::to_string(placed->id),
                                                       matrix,
                                                       m_revision);
        next->draws.insert(next->draws.end(), draws->draws.begin(), draws->draws.end());
    }
    m_key = std::move(key);
    m_shown = std::move(next);
    return m_shown;
}

ContainerSnapshot ContainerDraws::AddTo(ContainerSnapshot world) {
    if (!m_shown)
        return world;
    if (!world)
        return m_shown;
    // Copied only when either side changed: a world has thousands of draws.
    if (m_combined && m_world == world && m_combined->revision == m_revision)
        return m_combined;
    auto combined = std::make_shared<StaticDrawSnapshot>(*world);
    combined->revision = m_revision;
    combined->draws.insert(combined->draws.end(), m_shown->draws.begin(), m_shown->draws.end());
    m_world = std::move(world);
    m_combined = std::move(combined);
    return m_combined;
}

} // namespace Luminumbra::Client::App
