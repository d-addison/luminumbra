#!/usr/bin/env bash
# Run from the checkout on the native graphics host. Keep the output private.
set -euo pipefail
if [[ $# != 4 ]]; then
    echo "Usage: bash $0 CLIENT QA_CLIENT CONTENT_PACK FRESH_DIRECTORY" >&2
    exit 2
fi
client=$1
qa=$2
pack=$3
mkdir -- "$4"
out=$(cd "$4" && pwd)
sha256sum -- "$client" "$qa" "$pack" >"$out/inputs.sha256"
common=(--no-ui --no-menu-backdrop --auto-create-world --auto-enter-world --world-preset default)
export LUMIN_RENDER_SCALE=1
scenes=$out/scenes
python3 -B tools/rendering/acceptance/scene_matrix.py --out "$scenes"
status=0
# Finish the paired observations even if a visual check reports a defect.
check_visual() {
    "$@" || status=1
}

# Each benchmark supplies one settled frame. Only geometry, pose and settlement
# are checked here. The source planes come from that same frame before present.
capture_planes() {
    local name=$1 scene=$2 height=$3
    shift 3
    "$client" --hidden-window --no-audio "${common[@]}" --save-root "$out/$name-saves" \
        --scene-config "$scenes/$scene.scene.json" --render-benchmark "$out/$name.json" \
        --render-benchmark-warmup 400 --render-benchmark-frames 1 \
        --render-benchmark-aovs "$out/$name" "$@"
    python3 -B tools/perf/validate_render_capture.py "$out/$name.json" \
        --position 8 "$height" 8 --yaw 35 --pitch -6 --tod 0.04 --fov 110 \
        --require-geometry --require-settled
    check_visual python3 -B tools/visual_critique.py scene "$out/$name/color.ppm" \
        --config "$scenes/$scene.scene.json" --strict --json "$out/$name.critique.json"
}
capture_planes high high.clear 112
capture_planes high-no-aerial high.clear 112 \
    --isolation-layers terrain,farfield,water,foliage,particles,skinned,skybox,lightning
check_visual python3 -B tools/rendering/acceptance/visual_defect_pairs.py soil \
    "$out/high" "$out/high-no-aerial" >"$out/high-soil.json"
capture_planes ground ground.clear 19.1
capture_planes ground-no-water ground.clear 19.1 \
    --isolation-layers terrain,farfield,foliage,particles,skinned,skybox,aerial,lightning
capture_planes snow ground.snow 19.1
capture_planes snow-no-particles ground.snow 19.1 \
    --isolation-layers terrain,farfield,water,foliage,skinned,skybox,aerial,lightning
capture_planes rain ground.rain 19.1

# Keep the low-resolution canopy comparison separate from the native-scale sweep.
for ao in 1 0; do
    LUMIN_RENDER_SCALE=0.5 LUMIN_CAVE_AO=$ao capture_planes "canopy-ao-$ao" ground.clear 19.1
done
check_visual python3 -B tools/rendering/acceptance/visual_defect_pairs.py canopy \
    "$out/canopy-ao-1" "$out/canopy-ao-0" >"$out/canopy-pair.json"
"$qa" --hidden-window --no-audio "${common[@]}" --save-root "$out/sweep-saves" \
    --scenario world_visual_sweep --timed-run 30 --runtime-artifact-dir "$out/world"
python3 -B tools/gates/build-visual-sweep-montages.py "$out/world"
check_visual python3 -B tools/visual_critique.py analyze "$out/world" --strict

# Traverse a full day and include frame indices 40, 60, 95 and 133.
for mode in normal uncull; do
    extra=()
    if [[ $mode == uncull ]]; then extra=(--no-terrain-culling); fi
    check_visual "$client" --hidden-window --no-audio "${common[@]}" "${extra[@]}" \
        --save-root "$out/$mode-saves" --timelapse-frames 145 --timelapse-tod 0 \
        --timelapse-daystep 0.0069444444 --timelapse-vista --timelapse-pan 0.25 \
        --timelapse-ticks 60 --timelapse-weather clear --timelapse-dir "$out/$mode" \
        --verdict-out "$out/$mode-verdict.json"
    check_visual python3 -B tools/timelapse_critique.py analyze "$out/$mode" --strict \
        --verdict "$out/$mode-verdict.json" --json "$out/$mode.json"
done
python3 -B tools/rendering/acceptance/visual_defect_pairs.py pan \
    "$out/normal" "$out/uncull" >"$out/pan-pair.json"
check_visual python3 -B tools/frame_defects.py compare "$out/normal.json" "$out/uncull.json" \
    >"$out/edge-comparison.txt"
sha256sum -c "$out/inputs.sha256"
exit "$status"
