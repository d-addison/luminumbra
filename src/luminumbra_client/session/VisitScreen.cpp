#include "VisitScreen.h"

#include "PlayTogether.h"

namespace Luminumbra::Client {

VisitScreen NextVisitScreen(VisitScreen now, PlayStage stage, bool has_world, bool menu_is_free) {
    switch (stage) {
        case PlayStage::Playing:
            if (now == VisitScreen::None && !menu_is_free)
                return now;
            return has_world ? VisitScreen::World : now;
        case PlayStage::Joining:
        case PlayStage::Reconnecting:
            // A first join reports its progress on the page that started it.
            return now;
        default:
            return VisitScreen::None;
    }
}

} // namespace Luminumbra::Client
