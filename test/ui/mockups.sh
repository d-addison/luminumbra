#!/usr/bin/env bash
# From the source root after building worldgen_preview_test and ui_smoke_test.
set -eu
export TZ=UTC
bin=build/debug/bin
root=build/debug/test-artifacts/ui/mockups
"$bin/worldgen_preview_test" --gtest_also_run_disabled_tests --gtest_filter=WorldgenPreviewTest.DISABLED_MenuPlate
"$bin/ui_smoke_test" --gtest_also_run_disabled_tests --gtest_filter=UiSmokeTest.DISABLED_ThemeMockups
for theme in A B C; do
    montage "$root/$theme"/{main_menu,world_selection,world_creation,settings_graphics,settings_accessibility,pause,hud,developer,main_menu-800x600,main_menu-2560x1440}.png \
        -tile 2x5 -geometry 640x360+6+6 -depth 8 -background '#0d1012' "$root/$theme-sheet.png"
done
python3 -B test/ui/check_mockups.py --sheets
