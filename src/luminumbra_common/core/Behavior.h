#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace luminumbra::core {

// Registration binds operations to fields of a game-owned record. Bindings
// hold no instances, callbacks or storage addresses and can be constexpr.
template<typename State>
class Resource {
public:
    constexpr Resource(float State::*value, float minimum, float maximum)
        : value_(value)
        , minimum_(minimum)
        , maximum_(maximum) {
        if (!value || !(minimum <= maximum) || minimum < std::numeric_limits<float>::lowest() ||
            maximum > std::numeric_limits<float>::max())
            throw std::invalid_argument("Invalid resource binding");
    }

    constexpr float adjust(State& state, float delta) const noexcept {
        return state.*value_ = std::clamp(state.*value_ + delta, minimum_, maximum_);
    }

private:
    float State::*value_;
    float minimum_;
    float maximum_;
};

template<typename State>
class Lifetime {
public:
    constexpr Lifetime(std::uint32_t State::*age, std::uint32_t State::*limit)
        : age_(age)
        , limit_(limit) {
        if (!age || !limit || age == limit)
            throw std::invalid_argument("Invalid lifetime binding");
    }

    // Advance a live record up to its first terminal tick. An already
    // overdue record still spends one tick. The caller owns the transition.
    [[nodiscard]] constexpr bool advance(State& state, std::uint32_t elapsed) const noexcept {
        auto& age = state.*age_;
        const auto limit = state.*limit_;
        if (!elapsed)
            return false;
        const auto steps = age < limit ? std::min(elapsed, limit - age) : 1u;
        age += std::min(steps, std::numeric_limits<std::uint32_t>::max() - age);
        return age >= limit;
    }

private:
    std::uint32_t State::*age_;
    std::uint32_t State::*limit_;
};

// One selection per evaluation. Candidates can be registered in any order.
// Only the best candidate is retained. The host owns scoring and eligibility.
class UtilityChoice {
public:
    static constexpr std::size_t MaxActions = 256;
    explicit constexpr UtilityChoice(std::size_t budget = MaxActions) noexcept
        : remaining_(budget) {}

    [[nodiscard]] bool register_action(int id, float score) noexcept {
        if (id < 0 || !std::isfinite(score) || remaining_ == 0)
            return false;
        --remaining_;
        if (best_ < 0 || score > score_ || (score == score_ && id < best_)) {
            best_ = id;
            score_ = score;
        }
        return true;
    }

    [[nodiscard]] int selected() const noexcept {
        return best_;
    }

private:
    int best_ = -1;
    float score_ = 0;
    std::size_t remaining_;
};

} // namespace luminumbra::core
