#include "NeedsUse.h"

#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/SessionAction.h"

#include <algorithm>

namespace Luminumbra::Client::App {
namespace {
namespace body = luminumbra::body;

const world::GameSession::BodyParticipant* OwnBody(const world::GameSession& session,
                                                   std::uint64_t id) {
    const auto bodies = session.BodyParticipants();
    const auto own = std::ranges::find_if(bodies, [id](const auto& participant) {
        return participant.key.kind == body::BodyKind::Avatar && participant.key.id == id;
    });
    return own == bodies.end() ? nullptr : &*own;
}

std::string Escaped(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (c == '<')
            out += "&lt;";
        else if (c == '&')
            out += "&amp;";
        else
            out += c;
    }
    return out;
}

int Percent(std::uint32_t value) {
    return static_cast<int>(value / (world::kFullNeed / 100));
}

NeedLevel LevelOf(const NeedRow& row, int percent) {
    if (percent < row.bad)
        return NeedLevel::Bad;
    return percent < row.low ? NeedLevel::Low : NeedLevel::Fine;
}
} // namespace

std::optional<std::string>
FoodAtHand(const world::GameSession& session, std::uint64_t id, const world::SessionHands* hands) {
    const auto* own = OwnBody(session, id);
    if (!own)
        return std::nullopt;
    const auto edible = [&](std::uint32_t type) -> std::optional<std::string> {
        if (session.MayEat(own->key, type) != world::SessionActionResult::Done)
            return std::nullopt;
        std::string name = session.Items()->FindByType(type)->id;
        std::ranges::replace(name, '-', ' ');
        return name;
    };
    for (const auto& held : session.BodyCustody())
        if (held.object.parent == own->key && held.retained)
            if (auto name = edible(held.retained->type))
                return name;
    if (!hands)
        return std::nullopt;
    const auto& carried = hands->items[hands->in_hand];
    return carried ? edible(carried->type) : std::nullopt;
}

std::string EatPrompt(std::string_view food, std::string_view use_key) {
    return "<div><strong>" + Escaped(use_key) + "</strong> Eat " + Escaped(food) + "</div>";
}

std::optional<NeedValues> ReadNeeds(const world::GameSession& session, std::uint64_t id) {
    const auto* own = OwnBody(session, id);
    const auto* entry = own ? session.BodyRoster().Find(own->key) : nullptr;
    const auto* person = own && session.Needs() ? session.Needs()->Find(id) : nullptr;
    if (!person || !entry)
        return std::nullopt;
    // Stamina is in hundredths of a percent.
    return NeedValues{Percent(person->needs.food),
                      Percent(person->needs.warmth),
                      100 - Percent(person->needs.wetness),
                      entry->ledger.state().stamina / 100};
}

const std::vector<NeedsDisplay::Row>& NeedsDisplay::Update(const std::vector<NeedRow>& rows,
                                                           const NeedValues& values,
                                                           std::string_view world,
                                                           double now) {
    const bool first = m_world != world || m_rows.size() != rows.size();
    if (first) {
        m_world = world;
        m_rows.assign(rows.size(), {});
        m_until.assign(rows.size(), now);
    }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        auto& row = m_rows[i];
        const int percent = values[static_cast<std::size_t>(rows[i].need)];
        auto level = LevelOf(rows[i], percent);
        // Getting better counts a little later, so a value at the limit does not flicker.
        if (!first && level < row.level)
            level = std::min(row.level, LevelOf(rows[i], percent - kRecovered));
        row.worsened = !first && level > row.level;
        if (!first && (level != row.level || percent >= row.percent + kJump))
            m_until[i] = now + kShowSeconds;
        row.level = level;
        row.percent = percent;
        row.shown = level != NeedLevel::Fine || now < m_until[i];
    }
    return m_rows;
}

bool NeedsDisplay::Announce(std::string_view world, bool survival) {
    if (!survival) {
        m_announced.clear();
        return false;
    }
    if (m_announced == world)
        return false;
    m_announced = world;
    return true;
}

} // namespace Luminumbra::Client::App
