#!/usr/bin/env bash
# Use identical target sets and generated headers in the planner and its workers.
set -euo pipefail

case "$1" in
    gcc) cc=gcc; cxx=g++ ;;
    clang) cc=clang-18; cxx=clang++-18 ;;
    *) echo "Expected gcc or clang" >&2; exit 1 ;;
esac
build=$2
scenes=$3
init=${4:-scratch/offline-init.cmake}

python3 -I -B tools/ci/rmlui_source.py init --root "$build"
cmake -C "$init" -S . -B "$build" -G Ninja \
    "-DPython3_EXECUTABLE=$(python3 -I -B -c 'import sys; print(sys.executable)')" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_TESTING=ON \
    -DLUMINUMBRA_SHADER_SCENES="$scenes" -DLUMINUMBRA_ENABLE_DILIGENT=OFF \
    -DLUMINUMBRA_ENABLE_PREFAB_RUNTIME=ON -DLUMINUMBRA_BUILD_TOOLS=ON \
    -DLUMINUMBRA_ENABLE_STATIC_PREVIEW=ON -DLUMINUMBRA_RECOVERY_LAB=ON \
    -DLUMINUMBRA_WARNINGS_AS_ERRORS=ON -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx"
cmake --build "$build" --target glad --parallel 1
