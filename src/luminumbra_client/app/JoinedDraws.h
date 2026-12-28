#pragma once

#include <luminumbra/rendering/StaticScene.h>

#include <memory>
#include <utility>

namespace Luminumbra::Client::App {

// Two draw lists as one. A new list means new uploads, so it copies only when a side changed.
class JoinedDraws {
public:
    using Draws = std::shared_ptr<const Rendering::StaticDrawSnapshot>;

    // Either side may be null. The revision is that of `first`.
    Draws Join(Draws first, Draws second) {
        if (!first || !second) {
            *this = {};
            return first ? first : second;
        }
        if (m_joined && m_first == first && m_second == second)
            return m_joined;
        auto joined = std::make_shared<Rendering::StaticDrawSnapshot>(*first);
        joined->draws.insert(joined->draws.end(), second->draws.begin(), second->draws.end());
        m_first = std::move(first);
        m_second = std::move(second);
        m_joined = std::move(joined);
        return m_joined;
    }

private:
    Draws m_first, m_second, m_joined;
};

} // namespace Luminumbra::Client::App
