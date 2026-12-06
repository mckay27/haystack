#!/usr/bin/env bash
# Run idf.py with ESP-IDF's environment loaded, from any shell (fish included).
#   tools/idf.sh build | flash monitor | menuconfig | ...
#   HAYSTACK_BOARD=rev2 tools/idf.sh build
# ESP-IDF is found, in order:
#   1. an already activated environment (idf.py on PATH, e.g. inside `eim shell`)
#   2. $IDF_PATH/export.sh
#   3. the version selected in EIM (~/.espressif/tools/eim_idf.json)
#   4. ~/esp/esp-idf/export.sh
set -euo pipefail

eim_activation_script() {
    local json="${EIM_IDF_JSON:-$HOME/.espressif/tools/eim_idf.json}"
    [[ -f "$json" ]] || return 1
    python3 -c '
import json, sys
d = json.load(open(sys.argv[1]))
sel = d.get("idfSelectedId")
for i in d.get("idfInstalled", []):
    if i.get("id") == sel:
        print(i["activationScript"]); break
' "$json"
}

# The activation scripts read unset variables (e.g. $ZSH_VERSION), so relax -u while loading them.
set +u
if [[ -n "${IDF_PATH:-}" ]] && command -v idf.py >/dev/null 2>&1; then
    : # already activated
elif [[ -n "${IDF_PATH:-}" && -f "$IDF_PATH/export.sh" ]]; then
    # shellcheck disable=SC1091
    . "$IDF_PATH/export.sh" >/dev/null
elif script="$(eim_activation_script)" && [[ -n "$script" && -f "$script" ]]; then
    # shellcheck disable=SC1090
    . "$script" >/dev/null
elif [[ -f "$HOME/esp/esp-idf/export.sh" ]]; then
    # shellcheck disable=SC1091
    . "$HOME/esp/esp-idf/export.sh" >/dev/null
else
    echo "ESP-IDF not found: install it with EIM, or set IDF_PATH" >&2
    exit 1
fi
set -u
cd "$(dirname "$0")/.."
# HAYSTACK_BOARD=rev1|rev1-mod|rev2 builds that board in build-<board>/ with its own
# sdkconfig there. Unset: build/ and ./sdkconfig, board chosen in menuconfig.
if [[ -n "${HAYSTACK_BOARD:-}" ]]; then
    if [[ ! -f "boards/$HAYSTACK_BOARD.defaults" ]]; then
        echo "Unknown HAYSTACK_BOARD '$HAYSTACK_BOARD' (choose from: $(cd boards && ls -- *.defaults | sed 's/\.defaults$//' | xargs))" >&2
        exit 1
    fi
    exec idf.py -B "build-$HAYSTACK_BOARD" -D SDKCONFIG="$PWD/build-$HAYSTACK_BOARD/sdkconfig" \
        -D HAYSTACK_BOARD="$HAYSTACK_BOARD" "$@"
fi
exec idf.py "$@"
