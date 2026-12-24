#pragma once

// When and where the feet of drawn animals meet the ground. Presentation only.

#include "../../../include/luminumbra/core/Types.h"
#include "app/WildlifeLibrary.h"

#include <functional>
#include <span>
#include <string>
#include <vector>

#include <entt/entt.hpp>

namespace Luminumbra::Client {

struct WildlifeContact {
    entt::entity animal = entt::null;
    Vec3 position{0.0f};
    const WildlifeFoot* foot = nullptr; // owned by the library
};

// What the audio system plays for a contact, in the form the player's footsteps
// use: an event name and a place for IAudioManager::PlayOneShot.
struct WildlifeFootfall {
    std::string event;
    Vec3 position{0.0f};
};

inline constexpr float kAudibleFootfallDistance = 35.0f;

// The footfalls near enough to `listener` to hear. `surface_event` names the footstep
// of the ground at a place, for feet that sound like what they step on.
std::vector<WildlifeFootfall>
HeardFootfalls(std::span<const WildlifeContact> contacts,
               const Vec3& listener,
               const std::function<std::string(const Vec3&)>& surface_event);

} // namespace Luminumbra::Client
