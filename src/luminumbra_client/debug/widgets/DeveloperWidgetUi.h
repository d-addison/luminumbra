#pragma once

#include "debug/DeveloperConsole.h"
#include "ui/Theme.h"

namespace Luminumbra::Client::Debug {
void ApplyDeveloperTheme(const UI::Theme& theme = {}, const std::string& asset_root = {});
void PrepareDeveloperPanel(const std::optional<DeveloperPanelLayout>& layout,
                           float width,
                           float height);
std::optional<DeveloperPanelLayout> CaptureDeveloperPanel(bool open);
void DrawDeveloperWidget(DeveloperWidgetRegistry& widgets,
                         DeveloperFrameAdapter& frame,
                         const WidgetDef& def,
                         const DrawFn& contents);
// Place of a passive overlay in the player's display layout, in window pixels. Drawing fills in
// the size, which is the previous frame's after a change.
struct OverlayPlacement {
    float x = 0.0f;
    float y = 0.0f;
    float scale = 1.0f;
    float opacity = 1.0f;
    float width = 0.0f;
    float height = 0.0f;
};
void DrawDeveloperWidget(DeveloperWidgetRegistry& widgets,
                         DeveloperFrameAdapter& frame,
                         const WidgetDef& def,
                         const DrawFn& contents,
                         OverlayPlacement* overlay);
} // namespace Luminumbra::Client::Debug
