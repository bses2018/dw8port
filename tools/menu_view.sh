#!/bin/bash
# Pictures of the in-game menu without the game: tools/menu_view.sh <folder> <width>x<height> [background.ppm]
# Needs the clang64 shell environment (msys2-env.sh). Builds into out/menu_view.
set -e
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -W 2>/dev/null || pwd)"
out="$here/out/menu_view"; mkdir -p "$out"
o="$here/gpu/shim/ucport_overlay.cpp"
tr -d '\r' < "$o" | sed -n '/^\/\/ ---- Menu model: a tab/,/^\/\/ dw8port: keyboard and mouse bindings/p' > "$out/menu_view_rows.inc"
tr -d '\r' < "$o" | sed -n '/^struct Tab {/,/^#include "ucport_menu_dw8.inc"/p' > "$out/menu_view_draw.inc"
f="$here/gpu/third_party/fonts"; im="$here/gpu/third_party/imgui"
unset TMPDIR; export TMP="$(cygpath -w "$out")"; export TEMP="$TMP"
clang++ -std=c++23 -O1 -w -I"$out" -I"$here/gpu/shim" -I"$im" -I"$here/src" ${SDL_INC:+-I"$SDL_INC"} \
  -DUC_FONT_PATH="\"$(cygpath -m "$f")/DejaVuSans.ttf\"" -DUC_FONT_MEDIUM_PATH="\"$(cygpath -m "$f")/BarlowCondensed-Medium.ttf\"" \
  -DUC_FONT_BOLD_PATH="\"$(cygpath -m "$f")/BarlowCondensed-Bold.ttf\"" \
  "$here/tools/menu_view.cpp" "$here/tools/menu_view_stubs.cpp" "$im/imgui.cpp" "$im/imgui_draw.cpp" "$im/imgui_tables.cpp" "$im/imgui_widgets.cpp" \
  -static -o "$out/menu_view.exe"
"$out/menu_view.exe" "$@"
