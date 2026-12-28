#pragma once

// One frame of world input. Solo play and visits use the same action edges and prompts.
#include "luminumbra/core/Types.h"
#include "player/InputActions.h"

#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <optional>
#include <string>
#include <string_view>

struct GLFWwindow;
namespace Luminumbra::Rendering {
class Camera;
}
namespace Luminumbra::world {
class GameSession;
struct SessionHands;
} // namespace Luminumbra::world
namespace Luminumbra::Client {
class IAudioManager;
class LocalBodyHost;
namespace Audio {
struct WorldSound;
}
} // namespace Luminumbra::Client

namespace Luminumbra::Client::App {
enum class PlantVerb : std::uint8_t;
struct ClientAppContext;
struct ContainerHands;
struct ProcgenPlantState;
class UiInputRouter;

struct PlayerVerbs {
    ClientAppContext& app;
    GLFWwindow* window;
    const UiInputRouter& router;
    const LocalBodyHost& player;
    Rendering::Camera& camera;
    IAudioManager* audio;
    world::GameSession& session;
    // The settled eye of the body, or the camera position while it is unavailable.
    std::optional<glm::vec3> ray = {};

    [[nodiscard]] glm::vec3 Eye() const;
    [[nodiscard]] bool Down(int key) const;
    [[nodiscard]] bool Down(InputAction action) const;
    [[nodiscard]] bool Pressed(InputAction action, bool& previous) const;
    [[nodiscard]] bool PlantPressed() const;
    [[nodiscard]] std::string Label(InputAction action) const;
    bool Send(Audio::WorldSound sound, const glm::vec3& at) const;
    void Play(const char* event, const glm::vec3& at) const;
    void Strike(std::string_view material, const char* recording, const glm::vec3& at) const;
};

struct FoodUse {
    std::uint64_t body = 0;
    const world::SessionHands* hands = nullptr;
    std::function<void()> eat;
};

void CycleFarmSpecies(const PlayerVerbs& verbs);
[[nodiscard]] std::optional<PlantVerb>
UsePlantOrFood(const PlayerVerbs& verbs, const Vec3* aim, bool busy, const FoodUse& food);
[[nodiscard]] bool HandleFarmingVerbs(const PlayerVerbs& verbs,
                                      ProcgenPlantState& plants,
                                      bool busy,
                                      const FoodUse& food);
[[nodiscard]] bool
HandleContainerVerbs(const PlayerVerbs& verbs, const ContainerHands& hands, bool busy, double now);
// Drain once per frame, including quick taps whose release has already arrived.
void DispatchSeedDrops(LocalBodyHost& player,
                       world::GameSession& session,
                       const glm::vec3& forward);
} // namespace Luminumbra::Client::App
