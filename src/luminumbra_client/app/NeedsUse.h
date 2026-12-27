#pragma once

// Eating the food in the hand, and when the needs of the player's own body are worth showing.
// The simulation decides both; this only reads it.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {
class GameSession;
struct GroundObject;
struct SessionHands;
} // namespace Luminumbra::world

namespace Luminumbra::Client::App {

// The item in the hand of this body: the hand of the body itself, else what a visitor carries
// in hand. Null when the hand is empty.
[[nodiscard]] const world::GroundObject*
ItemAtHand(const world::GameSession& session, std::uint64_t body, const world::SessionHands* hands);

// The name of the food that this body could eat now, such as "cooked fish". Nothing while the
// body is well fed. `hands` is what a visitor carries besides what the body holds.
[[nodiscard]] std::optional<std::string>
FoodAtHand(const world::GameSession& session, std::uint64_t body, const world::SessionHands* hands);
// Inner RML of the prompt.
[[nodiscard]] std::string EatPrompt(std::string_view food, std::string_view use_key);

enum class Need : std::uint8_t {
    Food,
    Warmth,
    Dryness,
    Energy
};
inline constexpr std::array<std::string_view, 4> kNeedNames{"food", "warmth", "dryness", "energy"};
using NeedValues = std::array<int, kNeedNames.size()>; // percent, 100 is fine

// Nothing when the body has no needs in this world.
[[nodiscard]] std::optional<NeedValues> ReadNeeds(const world::GameSession& session,
                                                  std::uint64_t body);

// One row of the display. The page says which, see hud.rml.
struct NeedRow {
    Need need = Need::Food;
    int low = 0; // percent: shown below this
    int bad = 0; // percent: marked below this
};

enum class NeedLevel : std::uint8_t {
    Fine,
    Low,
    Bad
};

// Shows a need while it is low, and for a moment after its level changed or it jumped up, as
// after a meal. Everything else stays out of the way.
class NeedsDisplay {
public:
    static constexpr double kShowSeconds = 4.5;
    static constexpr int kJump = 3;      // percent within one update
    static constexpr int kRecovered = 5; // percent above a limit, so a value at it does not flicker

    struct Row {
        bool shown = false;
        NeedLevel level = NeedLevel::Fine;
        int percent = 100;
        bool worsened = false; // in this update
        bool operator==(const Row&) const = default;
    };
    // `world` tells worlds apart: the first look at one is no change.
    const std::vector<Row>& Update(const std::vector<NeedRow>& rows,
                                   const NeedValues& values,
                                   std::string_view world,
                                   double now);
    // True once in every world that follows the survival rule.
    [[nodiscard]] bool Announce(std::string_view world, bool survival);

private:
    std::string m_world;
    std::string m_announced;
    std::vector<Row> m_rows;
    std::vector<double> m_until;
};

} // namespace Luminumbra::Client::App
