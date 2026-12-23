#!/usr/bin/env bash
# Run from the source root under Xvfb. --sheets-only reuses the measured frames.
set -eu
export TZ=UTC
export MAGICK_THREAD_LIMIT=2
bin=build/debug/bin
ui=build/debug/test-artifacts/ui
root=$ui/theme-c
if [[ ${1:-} != --sheets-only ]]; then
    "$bin/worldgen_preview_test" --gtest_also_run_disabled_tests --gtest_filter=WorldgenPreviewTest.DISABLED_MenuPlate
    "$bin/ui_smoke_test" --gtest_also_run_disabled_tests --gtest_filter='Ui/ThemeCReview.DISABLED_Capture/*'
fi
python3 -B test/ui/check_mockups.py --theme-c
views=(main_menu world_selection world_creation preview settings_display settings_graphics
       settings_audio settings_controls settings_accessibility pause hud gallery
       photo_mode verdict codex loading progress overwrite delete toast error developer)
style=(-background '#091415' -fill '#d0d4c3' -font data/fonts/Lora/static/Lora-Medium.ttf -pointsize 16)
sheet=()
sizes=()
for view in "${views[@]}"; do
    title=${view//_/ }
    sheet+=(-label "${title^}" "$root/default/1280x720/$view.png")
    for size in 800x600 2560x1440; do
        sizes+=(-label "${title^}   /   $size   /   150%" "$root/large/$size/$view.png")
    done
done
for view in main_menu settings_accessibility; do
    sheet+=(-label "${view//_/ }   /   150%" "$root/large/1280x720/$view.png")
done
montage "${style[@]}" "${sheet[@]}" -tile 4x -geometry 560x315+8+8 -depth 8 "$ui/theme-c-sheet.png"
montage "${style[@]}" "${sizes[@]}" -tile 4x -geometry 480x300+8+8 -depth 8 "$ui/theme-c-sizes.png"
# The archived phase-one run uses the same fixtures and sidecar naming.
before=$ui/theme-c-before/default/1280x720
if [[ -d $before ]]; then
    pairs=$ui/theme-c-pairs
    mkdir -p "$pairs"
    for view in "${views[@]}"; do
        title=${view//_/ }
        montage "${style[@]}" -label "${title^}   /   Before" "$before/$view.png" \
            -label "${title^}   /   After" "$root/default/1280x720/$view.png" \
            -tile 2x1 -geometry 1280x720+8+8 -depth 8 "$pairs/$view.png"
    done
fi
python3 -B test/ui/check_mockups.py --theme-c --sheets
