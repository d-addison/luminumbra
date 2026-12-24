#pragma once

// Which screen a visit to a hosted world needs. It decides only; the client carries it out.

namespace Luminumbra::Client {

enum class PlayStage;

enum class VisitScreen {
    // The menu or the player's own world.
    None,
    // The visit goes on, but its world was just released: a newer copy is on its way.
    Waiting,
    // The visited world is shown, or being prepared for it.
    World
};

// `has_world` is SessionVisit::world(). `menu_is_free` is false while the player's own world is
// shown or loading, which a visit must not replace.
[[nodiscard]] VisitScreen
NextVisitScreen(VisitScreen now, PlayStage stage, bool has_world, bool menu_is_free);

} // namespace Luminumbra::Client
