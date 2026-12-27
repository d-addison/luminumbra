#include "app/PropUse.h"

#include "luminumbra_common/world/GameSession.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>

namespace Luminumbra::Client::App {
namespace {

constexpr double kSetDownMetres = 1.5; // level; LooseProps throws beyond 1.6
constexpr double kArmsLength = 1.1;
constexpr double kThrowMetres = 6.0;
constexpr double kAround = 0.08; // a small prop is still easy to look at

// Distance along the ray to the prop's bounds, when it meets them.
std::optional<double> Meets(const world::LooseProp& prop,
                            const World::PropShape& shape,
                            const glm::dvec3& eye,
                            const glm::dvec3& ahead) {
    const auto back = glm::inverse(glm::dquat(prop.rotation));
    const auto from = back * (eye - prop.position);
    const auto way = back * ahead;
    double enter = 0, leave = std::numeric_limits<double>::max();
    for (int axis = 0; axis < 3; ++axis) {
        const double low = static_cast<double>(shape.low[axis]) - kAround;
        const double high = static_cast<double>(shape.high[axis]) + kAround;
        if (std::abs(way[axis]) < 1e-9) {
            if (from[axis] < low || from[axis] > high)
                return std::nullopt;
            continue;
        }
        const double a = (low - from[axis]) / way[axis];
        const double b = (high - from[axis]) / way[axis];
        enter = std::max(enter, std::min(a, b));
        leave = std::min(leave, std::max(a, b));
    }
    return enter <= leave ? std::optional(enter) : std::nullopt;
}

double TopOf(const world::LooseProp& prop, const World::PropShape& shape) {
    double top = -std::numeric_limits<double>::max();
    for (int corner = 0; corner < 8; ++corner) {
        const glm::dvec3 at((corner & 1) != 0 ? shape.high.x : shape.low.x,
                            (corner & 2) != 0 ? shape.high.y : shape.low.y,
                            (corner & 4) != 0 ? shape.high.z : shape.low.z);
        top = std::max(top, (glm::dquat(prop.rotation) * at).y);
    }
    return prop.position.y + top;
}

double Level(const glm::dvec3& way) {
    return std::hypot(way.x, way.z);
}

glm::dvec3 Ahead(const glm::dvec3& front) {
    const double length = glm::length(front);
    return length > 0.001 ? front / length : glm::dvec3(0, 0, 1);
}

std::string Name(const world::LooseProps& props, const world::LooseProp& prop) {
    if (World::PropPieceOf(prop.id) != 0)
        return "the piece";
    const auto* kind = props.Kinds() ? props.Kinds()->Find(prop.kind) : nullptr;
    for (const char* word : {"barrel", "crate", "pot", "basket", "bucket", "sack", "jar"})
        if (kind && kind->part.find(word) != std::string::npos)
            return std::string("the ") + word;
    return "it";
}

std::string Escaped(std::string_view text) {
    std::string out;
    for (const char c : text)
        out += c == '<' ? std::string("&lt;") : c == '&' ? std::string("&amp;") : std::string(1, c);
    return out;
}

} // namespace

std::optional<PropSight> PropInSight(const world::LooseProps& props,
                                     const glm::dvec3& eye,
                                     const glm::dvec3& front,
                                     double reach,
                                     std::uint64_t skip) {
    const auto ahead = Ahead(front);
    std::optional<PropSight> best;
    // Props are at most a few metres large, so their centres are not far beyond the reach.
    for (const auto& prop : props.Near(eye, reach + 4.0)) {
        const auto* shape = props.ShapeOf(prop);
        if (prop.id == skip || !shape)
            continue;
        const auto distance = Meets(prop, *shape, eye, ahead);
        if (distance && *distance <= reach && (!best || *distance < best->distance))
            best = PropSight{prop.id, *distance, props.CenterOf(prop)};
    }
    return best;
}

glm::dvec3 PropSetDownAim(const world::LooseProps& props,
                          std::uint64_t held,
                          const PropGroundHeight& ground,
                          const glm::dvec3& eye,
                          const glm::dvec3& front) {
    const auto ahead = Ahead(front);
    double free = kPropSightMetres;
    if (const auto sight = PropInSight(props, eye, front, kPropSightMetres, held)) {
        const auto below = props.Find(sight->id);
        const auto* shape = below ? props.ShapeOf(*below) : nullptr;
        if (below && shape && Level(sight->aim - eye) <= kSetDownMetres)
            return {sight->aim.x, TopOf(*below, *shape), sight->aim.z};
        free = sight->distance;
    }
    constexpr double kStep = 0.05;
    for (double along = 0; along <= free; along += kStep) {
        const auto at = eye + ahead * along;
        if (Level(at - eye) > kSetDownMetres)
            break;
        const double height = ground(at.x, at.z);
        // Not between the player's own feet.
        if (at.y <= height && Level(at - eye) >= 0.6)
            return {at.x, height, at.z};
    }
    const double level = Level(ahead);
    const auto way = level > 0.001 ? glm::dvec3(ahead.x, 0, ahead.z) / level : glm::dvec3(0, 0, 1);
    const auto at = eye + way * kArmsLength;
    return {at.x, ground(at.x, at.z), at.z};
}

glm::dvec3
PropThrowAim(const PropGroundHeight& ground, const glm::dvec3& eye, const glm::dvec3& front) {
    auto aim = eye + Ahead(front) * kThrowMetres;
    aim.y = std::max(aim.y, ground(aim.x, aim.z));
    return aim;
}

std::string PropCommand(PropVerb verb, const glm::dvec3& aim) {
    const char* name = verb == PropVerb::PickUp    ? "prop.pick_up"
                       : verb == PropVerb::Release ? "prop.throw"
                                                   : "prop.strike";
    std::array<char, 160> line{};
    std::snprintf(line.data(), line.size(), "%s %.3f %.3f %.3f", name, aim.x, aim.y, aim.z);
    return line.data();
}

std::uint64_t LoneAvatar(const world::GameSession& session) {
    std::uint64_t body = 0;
    for (const auto& participant : session.BodyParticipants()) {
        if (participant.key.kind != luminumbra::body::BodyKind::Avatar)
            continue;
        if (body != 0)
            return 0;
        body = participant.key.id;
    }
    return body;
}

bool AvatarIsDown(const world::GameSession& session, std::uint64_t body) {
    if (body == 0)
        return false;
    for (const auto& participant : session.BodyParticipants()) {
        if (participant.key.kind == luminumbra::body::BodyKind::Avatar &&
            participant.key.id == body)
            return session.BodyIsDown(participant.key);
    }
    return false;
}

std::string PropPrompt(const world::LooseProps& props,
                       const std::optional<world::LooseProp>& held,
                       const std::optional<PropSight>& sight,
                       const PropKeys& keys) {
    std::string out;
    const auto line = [&](const std::string& key, const std::string& text) {
        if (!key.empty())
            out += "<div><strong>" + Escaped(key) + "</strong> " + text + "</div>";
    };
    if (held) {
        if (held->state != world::LoosePropState::Held) {
            line(keys.take, "let go of " + Name(props, *held));
            return out;
        }
        line(keys.take, "set down " + Name(props, *held));
        line(keys.toss, "throw");
        return out;
    }
    if (!sight)
        return out;
    const auto prop = props.Find(sight->id);
    if (!prop || prop->holder != 0)
        return out;
    const auto* shape = props.ShapeOf(*prop);
    if (!shape)
        return out;
    if (shape->Kilograms() <= world::LooseProps::kCarryKg)
        line(keys.take, "pick up " + Name(props, *prop));
    else if (shape->Kilograms() <= world::LooseProps::kDragKg)
        line(keys.take, "drag " + Name(props, *prop));
    else
        out += "<div>Too heavy to move.</div>";
    if (sight->distance <= kPropStrikeMetres)
        line(keys.strike, "hit");
    return out;
}

} // namespace Luminumbra::Client::App
