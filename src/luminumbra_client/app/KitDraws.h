#pragma once

#include "app/HeldDraws.h"
#include "app/JoinedDraws.h"

#include <stdexcept>
#include <utility>

namespace Luminumbra::Client::App {

class KitDraws {
public:
    using Draws = HeldDraws::Draws;

    Draws Compose(Draws world, Draws placed, Draws preview, HeldDraws* held) {
        auto scene = m_world.Join(std::move(world), std::move(placed));
        // Only a visible preview must fit in full alongside the entire world.
        if (preview && !preview->draws.empty()) {
            const auto count = scene ? scene->draws.size() : 0;
            if (count > HeldDraws::kDrawLimit ||
                preview->draws.size() > HeldDraws::kDrawLimit - count)
                throw std::invalid_argument("Kit draws exceed the static draw budget.");
        } else {
            preview.reset();
        }
        scene = m_preview.Join(std::move(scene), std::move(preview));
        return (held ? *held : m_unheld).AddTo(std::move(scene));
    }

private:
    JoinedDraws m_world, m_preview;
    HeldDraws m_unheld{nullptr};
};

} // namespace Luminumbra::Client::App
