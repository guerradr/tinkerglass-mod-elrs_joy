#!/bin/sh
# Build ui_view for the host (-DTG_HOST) and render its four demo states to PPM + PNG.
#
# Needs a POSIX C toolchain with the SDK's host requirements (poll, dlfcn, pthread):
# Linux or MSYS2. Windows w64devkit alone cannot compile the upstream tg_ui host build.
# Requires a tinkerglass checkout with the toolkit sources and fonts (vendor/tinkerglass by default).
#
#   sh mod/test/run_ui_preview.sh
#   TG_CHECKOUT=/path/to/tinkerglass sh mod/test/run_ui_preview.sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$ROOT"
CC=${CC:-gcc}
TG_CHECKOUT=${TG_CHECKOUT:-$ROOT/vendor/tinkerglass}
OUT=${OUT:-build/ui}
PY=${PYTHON:-}
if [ -z "$PY" ]; then
    if command -v python3 >/dev/null 2>&1; then PY=python3; else PY=python; fi
fi
mkdir -p "$OUT"

FONTS="$TG_CHECKOUT/device/lib/ui/font"
if [ ! -d "$FONTS" ]; then
    echo "run_ui_preview.sh: toolkit fonts not found at $FONTS (set TG_CHECKOUT)" >&2
    exit 1
fi

echo "== build ui_view (host, $CC) =="
# shellcheck disable=SC2086
"$CC" -DTG_HOST -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter -Wno-format-truncation -std=gnu11 \
    -I "$TG_CHECKOUT/device/sdk" -I "$TG_CHECKOUT/device/runtime/common" -I "$TG_CHECKOUT/device/lib/ui" \
    -I mod/core -I mod/src -I mod/gen \
    -o "$OUT/ui_view" mod/src/ui_view.c \
    "$TG_CHECKOUT/device/lib/ui/ui.c" "$TG_CHECKOUT/device/lib/ui/draw.c" \
    "$TG_CHECKOUT/device/runtime/common/tgc.c" -lm -lpthread

echo "== render demo states =="
export TG_UI_FONTS="$FONTS"
export TG_UI_KEYS=""
for state in active searching failsafe offline; do
    rm -f "$OUT/$state"-*.ppm "$OUT/$state".png
    export TG_UI_DUMP="$OUT/$state-%02d.ppm"
    "$OUT/ui_view" --demo "$state"
    # Frame 00 is tg_ui_open's initial message; frame 01 is the app's rendered view.
    if [ ! -s "$OUT/$state-01.ppm" ]; then
        echo "run_ui_preview.sh: $state did not produce $OUT/$state-01.ppm" >&2
        exit 1
    fi
    "$PY" mod/test/ppm_to_png.py "$OUT/$state-01.ppm" "$OUT/$state.png"
    echo "  $state -> $OUT/$state.png"
done

echo "== ui preview frames written to $OUT =="
